#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

fex_source=""
native_tooling=""
host_openssl_crypto=""
host_cc=""
host_cxx=""
build_dir="${FEX_NATIVE_THUNKGEN_BUILD_DIR:-/tmp/fex-native-thunkgen-wasm64-build}"
jobs=2
host_cflags="${CFLAGS:-}"
host_cxxflags="${CXXFLAGS:-}"
host_ldflags="${LDFLAGS:-}"

usage() {
  cat <<'EOF'
Usage: build-native-thunkgen.sh --fex-source PATH --native-tooling PATH \
                                [--host-cc PATH] [--host-cxx PATH] \
                                [--host-openssl-crypto PATH] \
                                [--host-cflags FLAGS] [--host-cxxflags FLAGS] \
                                [--host-ldflags FLAGS] \
                                [--build-dir PATH] [--jobs COUNT]

Build FEX's native thunkgen from the normal FEX Generator target. The
native-tooling directory must provide the LLVM/Clang CMake packages, headers,
and shared libraries used by thunkgen's parser. By default, native Clang is
selected from /usr/bin or PATH, falling back to the system cc/c++ pair; the
tooling package's Clang is used for parser resources and libraries, not assumed
to contain a native backend. --host-cc/--host-cxx can select other native Linux
compilers without changing the parser package. GCC and tooling with LLVM
bundled into clang-cpp build the normal ThunkLibs/Generator subdirectory.
Other Clang builds use FEX's top-level CMake entry. --host-openssl-crypto
selects the OpenSSL Crypto library when it lives outside default host paths.
Compiler and linker flags default to CFLAGS/CXXFLAGS/LDFLAGS and can be set
explicitly with the corresponding --host-*flags options. This build-host
toolchain is separate from the target Linux64-ABI wasm64 SDK used later by
build-host-thunks-wasm64.sh to parse target headers.

The default build directory is /tmp/fex-native-thunkgen-wasm64-build and the
default parallelism is -j2. The script builds only the native thunkgen target;
it does not build guest or host thunk libraries.
EOF
}

absolute_lexical_path() {
  local path="$1"
  if [[ $path != /* ]]; then
    path="$PWD/$path"
  fi
  # Keep the final symlink name: clang++ and llvm-ranlib select driver modes
  # from argv[0]. -s still makes paths absolute and removes lexical . / .. .
  realpath -m -s -- "$path"
}

while (($#)); do
  case "$1" in
  --fex-source | --native-tooling | --host-cc | --host-cxx | --host-openssl-crypto | \
  --host-cflags | --host-cxxflags | --host-ldflags | --build-dir | --jobs)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --fex-source) fex_source="$2" ;;
    --native-tooling) native_tooling="$2" ;;
    --host-cc) host_cc="$2" ;;
    --host-cxx) host_cxx="$2" ;;
    --host-openssl-crypto) host_openssl_crypto="$2" ;;
    --host-cflags) host_cflags="$2" ;;
    --host-cxxflags) host_cxxflags="$2" ;;
    --host-ldflags) host_ldflags="$2" ;;
    --build-dir) build_dir="$2" ;;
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

for required in fex_source native_tooling; do
  if [[ -z ${!required} ]]; then
    printf 'required argument is missing: --%s\n' "${required//_/-}" >&2
    usage >&2
    exit 2
  fi
done

if [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
  printf 'invalid --jobs value: %s\n' "$jobs" >&2
  exit 2
fi

for command_name in cmake ninja realpath file readelf awk uname pkg-config; do
  command -v "$command_name" >/dev/null || {
    printf 'required command is missing: %s\n' "$command_name" >&2
    exit 2
  }
done

fex_source="$(realpath -e -- "$fex_source")"
native_tooling="$(realpath -e -- "$native_tooling")"
build_dir="$(realpath -m -- "$build_dir")"
if [[ -n $host_openssl_crypto ]]; then
  host_openssl_crypto="$(realpath -e -- "$host_openssl_crypto")"
  if [[ ! -f $host_openssl_crypto ]]; then
    printf 'OpenSSL Crypto library is not a regular file: %s\n' "$host_openssl_crypto" >&2
    exit 2
  fi
fi

case "$build_dir/" in
/tmp/*) [[ $build_dir != /tmp ]] || { printf 'build directory must be a subdirectory of /tmp\n' >&2; exit 2; } ;;
*/.swarm-tmp/*) ;;
*)
  printf 'build directory must be under /tmp or .swarm-tmp: %s\n' "$build_dir" >&2
  exit 2
  ;;
esac

if [[ ! -f "$fex_source/CMakeLists.txt" || ! -f "$fex_source/ThunkLibs/Generator/CMakeLists.txt" ]]; then
  printf 'FEX source is missing the normal ThunkLibs/Generator CMake entry: %s\n' "$fex_source" >&2
  exit 2
fi

native_bin="$native_tooling/bin"
native_lib="$native_tooling/lib"
native_cmake="$native_lib/cmake"
select_default_host_compiler() {
  local clang_driver="$1"
  local standard_driver="$2"
  if [[ -x "/usr/bin/$clang_driver" ]]; then
    printf '/usr/bin/%s' "$clang_driver"
  elif command -v "$clang_driver" >/dev/null 2>&1; then
    command -v "$clang_driver"
  elif [[ -x "/usr/bin/$standard_driver" ]]; then
    printf '/usr/bin/%s' "$standard_driver"
  elif command -v "$standard_driver" >/dev/null 2>&1; then
    command -v "$standard_driver"
  else
    return 1
  fi
}
native_cc="$host_cc"
native_cxx="$host_cxx"
if [[ -z $native_cc ]]; then
  native_cc="$(select_default_host_compiler clang cc)" || {
    printf 'no native C compiler found; pass --host-cc PATH\n' >&2
    exit 2
  }
fi
if [[ -z $native_cxx ]]; then
  native_cxx="$(select_default_host_compiler clang++ c++)" || {
    printf 'no native C++ compiler found; pass --host-cxx PATH\n' >&2
    exit 2
  }
fi
parser_clang="$native_bin/clang"
native_ar="$native_bin/llvm-ar"
native_ranlib="$native_bin/llvm-ranlib"
llvm_dir="$native_cmake/llvm"
clang_dir="$native_cmake/clang"

for tool in "$native_cc" "$native_cxx" "$parser_clang"; do
  if [[ ! -x $tool || -d $tool ]]; then
    printf 'native compiler/parser tool is missing or not executable: %s\n' "$tool" >&2
    exit 2
  fi
done
for tool in "$native_ar" "$native_ranlib"; do
  if [[ ! -x $tool || -d $tool ]]; then
    printf 'native-tooling archiver tool is missing or not executable: %s\n' "$tool" >&2
    exit 2
  fi
done
native_cc="$(absolute_lexical_path "$native_cc")"
native_cxx="$(absolute_lexical_path "$native_cxx")"
parser_clang="$(absolute_lexical_path "$parser_clang")"
native_ar="$(absolute_lexical_path "$native_ar")"
native_ranlib="$(absolute_lexical_path "$native_ranlib")"
for material in \
  "$llvm_dir/LLVMConfig.cmake" \
  "$clang_dir/ClangConfig.cmake"; do
  if [[ ! -f $material ]]; then
    printf 'native-tooling development material is missing: %s\n' "$material" >&2
    exit 2
  fi
done

parser_dependencies="$(readelf -dW -- "$parser_clang")"
resolve_parser_library() {
  local name="$1"
  local needed
  # Some development packages export the versioned DSO through CMake and do
  # not install an unversioned linker name. Prefer the parser's exact SONAME
  # in the selected tooling prefix, keeping the unversioned spelling for
  # packages whose parser does not directly depend on the shared library.
  needed="$(awk -F '[][]' -v name="$name" '
    /\(NEEDED\)/ && ($2 == name ||
      (index($2, name ".") == 1 && substr($2, length(name) + 1) ~ /^\.[0-9.]+$/)) {
      if (!seen[$2]++) print $2
    }' <<<"$parser_dependencies")"
  if [[ $needed == *$'\n'* ]]; then
    printf 'parser libraries disagree on the required %s version:\n%s\n' "$name" "$needed" >&2
    return 2
  fi
  if [[ -n $needed && -f "$native_lib/$needed" ]]; then
    printf '%s\n' "$native_lib/$needed"
  elif [[ -f "$native_lib/$name" ]]; then
    if [[ -n $needed && $(read_elf_soname "$native_lib/$name") != "$needed" ]]; then
      printf 'parser library %s does not have required SONAME %s\n' "$native_lib/$name" "$needed" >&2
      return 2
    fi
    printf '%s\n' "$native_lib/$name"
  elif [[ -n $needed ]]; then
    printf 'required parser library is missing: %s/%s\n' "$native_lib" "$needed" >&2
    return 2
  else
    return 1
  fi
}

read_elf_soname() {
  readelf -dW -- "$1" | awk -F '[][]' '/\(SONAME\)/ {print $2}'
}

if ! parser_clang_library="$(resolve_parser_library libclang-cpp.so)"; then
  printf 'native-tooling clang-cpp library is missing or incompatible: %s\n' "$native_lib" >&2
  exit 2
fi
parser_dependencies+=$'\n'"$(readelf -dW -- "$parser_clang_library")"
if parser_llvm_library="$(resolve_parser_library libLLVM.so)"; then
  parser_layout=separate-llvm
else
  resolver_status=$?
  if [[ $resolver_status != 1 ]]; then
    exit "$resolver_status"
  fi
  # Missing a separate ELF is only a candidate for the bundled layout.
  # CMake below checks the imported targets before building and linking.
  parser_layout=llvm-in-clang-cpp
fi

read_elf_interpreter() {
  local elf="$1"
  readelf -lW -- "$elf" | sed -n 's/.*Requesting program interpreter: \(.*\)]/\1/p' | head -n 1
}

read_elf_search_path() {
  local elf="$1"
  local dynamic
  local search_path
  dynamic="$(readelf -dW -- "$elf")"
  search_path="$(sed -n 's/.*(RUNPATH).*Library runpath: \[\(.*\)\].*/\1/p' <<<"$dynamic" | head -n 1)"
  if [[ -z $search_path ]]; then
    search_path="$(sed -n 's/.*(RPATH).*Library rpath: \[\(.*\)\].*/\1/p' <<<"$dynamic" | head -n 1)"
  fi
  printf '%s' "$search_path"
}

parser_interpreter="$(read_elf_interpreter "$parser_clang")"
if [[ -z $parser_interpreter || $parser_interpreter != /* || ! -x $parser_interpreter ]]; then
  printf 'parser Clang has no usable ELF interpreter: %s (%s)\n' \
    "$parser_clang" "${parser_interpreter:-missing PT_INTERP}" >&2
  exit 2
fi

declare -A seen_parser_runtime_paths=()
parser_runtime_paths=()
add_elf_runtime_paths() {
  local elf="$1"
  local raw_search_path entry origin expanded resolved
  raw_search_path="$(read_elf_search_path "$elf")"
  if [[ -z $raw_search_path ]]; then
    printf 'parser runtime ELF has no RPATH/RUNPATH: %s\n' "$elf" >&2
    return 1
  fi

  origin="${elf%/*}"
  local -a entries=()
  IFS=: read -r -a entries <<<"$raw_search_path"
  for entry in "${entries[@]}"; do
    [[ -n $entry ]] || continue
    expanded="${entry//\$\{ORIGIN\}/$origin}"
    expanded="${expanded//\$ORIGIN/$origin}"
    if [[ $expanded == *'$'* ]]; then
      printf 'unsupported variable in parser ELF search path: %s (%s)\n' "$elf" "$entry" >&2
      return 1
    fi
    if [[ $expanded != /* ]]; then
      printf 'unresolved relative parser ELF search path: %s (%s)\n' "$elf" "$entry" >&2
      return 1
    fi
    if ! resolved="$(realpath -e -- "$expanded")" || [[ ! -d $resolved ]]; then
      printf 'parser ELF search directory does not exist: %s (%s)\n' "$elf" "$expanded" >&2
      return 1
    fi
    if [[ -z ${seen_parser_runtime_paths[$resolved]+present} ]]; then
      seen_parser_runtime_paths[$resolved]=1
      parser_runtime_paths+=("$resolved")
    fi
  done
}

parser_elfs=("$parser_clang" "$parser_clang_library")
if [[ -n $parser_llvm_library ]]; then
  parser_elfs+=("$parser_llvm_library")
fi
for parser_elf in "${parser_elfs[@]}"; do
  add_elf_runtime_paths "$parser_elf" || exit 2
done
if ((${#parser_runtime_paths[@]} == 0)); then
  printf 'parser ELF runtime profile contains no usable library directories\n' >&2
  exit 2
fi
parser_runtime_cmake="$(IFS=';'; printf '%s' "${parser_runtime_paths[*]}")"
parser_runtime_colon="$(IFS=':'; printf '%s' "${parser_runtime_paths[*]}")"

host_system="$(uname -s)"
if [[ $host_system != Linux ]]; then
  printf 'native thunkgen build currently requires a Linux host, got: %s\n' "$host_system" >&2
  exit 2
fi

host_arch="$(uname -m)"
case "$host_arch" in
x86_64 | amd64)
  host_arch_pattern='^(x86_64|amd64)(-|$)'
  host_triple=x86_64-unknown-linux-gnu
  elf_machine_pattern='Advanced Micro Devices X86-64'
  enable_x86_debug=ON
  ;;
aarch64 | arm64)
  host_arch_pattern='^(aarch64|arm64)(-|$)'
  host_triple=aarch64-unknown-linux-gnu
  elf_machine_pattern='AArch64'
  enable_x86_debug=OFF
  ;;
*)
  printf 'unsupported native host architecture: %s\n' "$host_arch" >&2
  exit 2
  ;;
esac

compiler_target() {
  local compiler="$1"
  local kind="$2"
  if [[ $kind == Clang ]]; then
    "$compiler" "--target=$host_triple" -dumpmachine
  else
    "$compiler" -dumpmachine
  fi
}
cc_version="$("$native_cc" --version 2>&1)"
cxx_version="$("$native_cxx" --version 2>&1)"
compiler_kind() {
  local version="$1"
  local compiler_path="$2"
  local compiler_name="${compiler_path##*/}"
  if [[ $version == *[Cc]lang* || $compiler_name == *clang* ]]; then
    printf 'Clang'
  elif [[ $version == *[Gg][Cc][Cc]* || $version == *'GNU'* || \
    $version == *'g++'* || $compiler_name == *gcc* || $compiler_name == *g++* ]]; then
    printf 'GNU'
  else
    printf 'unknown'
  fi
}
cc_kind="$(compiler_kind "$cc_version" "$native_cc")"
cxx_kind="$(compiler_kind "$cxx_version" "$native_cxx")"
if [[ $cc_kind == unknown || $cxx_kind == unknown ]]; then
  printf 'cannot identify host compiler family: C=%s CXX=%s\n' \
    "${cc_version%%$'\n'*}" "${cxx_version%%$'\n'*}" >&2
  exit 2
fi

cc_target="$(compiler_target "$native_cc" "$cc_kind")"
cxx_target="$(compiler_target "$native_cxx" "$cxx_kind")"
if [[ ! $cc_target =~ $host_arch_pattern || $cc_target != *linux* ]] ||
  [[ ! $cxx_target =~ $host_arch_pattern || $cxx_target != *linux* ]]; then
  printf 'native compilers must target this Linux host (%s); got C=%s CXX=%s\n' \
    "$host_arch" "$cc_target" "$cxx_target" >&2
  exit 2
fi

clang_resource_dir="$("$parser_clang" -print-resource-dir)"
if [[ ! -d $clang_resource_dir || ! -d $clang_resource_dir/include ]]; then
  printf 'parser Clang resource directory is missing builtin headers: %s\n' "$clang_resource_dir" >&2
  exit 2
fi
clang_resource_dir="$(realpath -e -- "$clang_resource_dir")"

# A Clang package can report an empty default target even though its native
# backend is available. Verify the explicitly selected host target by compiling
# tiny C and C++ objects and checking their ELF machine field before configure.
compiler_check_dir="$(mktemp -d -p /tmp fex-native-thunkgen-target-check.XXXXXX)"
trap 'rm -rf -- "$compiler_check_dir"' EXIT
printf 'int fex_native_target_check(void) { return 0; }\n' >"$compiler_check_dir/check.c"
printf 'extern "C" int fex_native_target_check_cpp(void) { return 0; }\n' >"$compiler_check_dir/check.cpp"

cc_args=()
cxx_args=()
if [[ $cc_kind == Clang ]]; then
  cc_args+=("--target=$host_triple")
fi
if [[ $cxx_kind == Clang ]]; then
  cxx_args+=("--target=$host_triple")
fi

"$native_cc" "${cc_args[@]}" -c -x c "$compiler_check_dir/check.c" -o "$compiler_check_dir/check-c.o"
"$native_cxx" "${cxx_args[@]}" -c -x c++ "$compiler_check_dir/check.cpp" -o "$compiler_check_dir/check-cxx.o"
for object in "$compiler_check_dir/check-c.o" "$compiler_check_dir/check-cxx.o"; do
  object_machine="$(readelf -h "$object" | sed -n 's/^[[:space:]]*Machine:[[:space:]]*//p')"
  if [[ $object_machine != "$elf_machine_pattern" ]]; then
    printf 'native compiler emitted the wrong ELF machine for %s: %s\n' "$host_arch" "$object_machine" >&2
    exit 2
  fi
done
rm -rf -- "$compiler_check_dir"
trap - EXIT

if [[ $parser_layout == llvm-in-clang-cpp ]]; then
  build_mode=bundled-llvm-generator
  cmake_source_dir="$(realpath -e -- "$(dirname -- "${BASH_SOURCE[0]}")/native-thunkgen")"
  cmake_build_dir="$build_dir/build"
  thunkgen="$cmake_build_dir/Bin/thunkgen"
elif [[ $cxx_kind == GNU ]]; then
  # The FEX top-level project intentionally rejects GCC. Build its exact
  # Generator subdirectory as a small native-only project instead; this keeps
  # the generator source and dependencies unchanged while allowing a host GCC.
  build_mode=generator-subdirectory
  cmake_source_dir="$build_dir/native-project"
  cmake_build_dir="$build_dir/build"
  mkdir -p -- "$cmake_source_dir"
  cat >"$cmake_source_dir/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.14)
project(FEXNativeThunkgen LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${cmake_build_dir}/Bin")

find_package(fmt QUIET)
if (NOT fmt_FOUND)
  set(FMT_INSTALL OFF)
  add_subdirectory("${fex_source}/External/fmt" fex-fmt)
endif()

add_subdirectory("${fex_source}/ThunkLibs/Generator" generator)
EOF
  thunkgen="$cmake_build_dir/Bin/thunkgen"
else
  # Clang can use FEX's regular top-level build, which also configures the
  # normal native generator target alongside the (disabled) other components.
  build_mode=top-level
  cmake_source_dir="$fex_source"
  cmake_build_dir="$build_dir"
  thunkgen="$cmake_build_dir/Bin/thunkgen"
fi

if [[ -f $cmake_build_dir/CMakeCache.txt ]]; then
  for cache_key in CMAKE_C_COMPILER CMAKE_CXX_COMPILER LLVM_DIR Clang_DIR FEX_NATIVE_THUNKGEN_FEX_SOURCE; do
    case "$cache_key" in
    CMAKE_C_COMPILER) expected="$native_cc" ;;
    CMAKE_CXX_COMPILER) expected="$native_cxx" ;;
    LLVM_DIR) expected="$llvm_dir" ;;
    Clang_DIR) expected="$clang_dir" ;;
    FEX_NATIVE_THUNKGEN_FEX_SOURCE) expected="$fex_source" ;;
    esac
    cached="$(sed -n "s/^${cache_key}:[^=]*=//p" "$cmake_build_dir/CMakeCache.txt" | head -n 1)"
    if [[ -n $cached && $cached != "$expected" ]]; then
      printf 'existing build directory uses a different %s: %s\n' "$cache_key" "$cached" >&2
      printf 'choose a fresh --build-dir under /tmp\n' >&2
      exit 2
    fi
  done
fi

printf 'FEX source: %s\n' "$fex_source"
printf 'Native tooling: %s\n' "$native_tooling"
printf 'Parser library layout: %s\n' "$parser_layout"
printf 'Parser ELF interpreter: %s\n' "$parser_interpreter"
printf 'Parser ELF runtime directories: %s\n' "$parser_runtime_colon"
printf 'Native host C compiler: %s (%s, %s)\n' "$native_cc" "$cc_kind" "$cc_target"
printf 'Native host C++ compiler: %s (%s, %s)\n' "$native_cxx" "$cxx_kind" "$cxx_target"
printf 'Native compiler object check: ELF machine %s\n' "$elf_machine_pattern"
printf 'Build mode: %s\n' "$build_mode"
printf 'Native LLVM CMake config: %s\n' "$llvm_dir/LLVMConfig.cmake"
printf 'Native Clang CMake config: %s\n' "$clang_dir/ClangConfig.cmake"
printf 'Parser Clang resource headers: %s\n' "$clang_resource_dir"
printf 'Build directory: %s\n' "$cmake_build_dir"

cmake_args=(
  -S "$cmake_source_dir"
  -B "$cmake_build_dir"
  -G Ninja
  -DCMAKE_C_COMPILER:FILEPATH="$native_cc"
  -DCMAKE_CXX_COMPILER:FILEPATH="$native_cxx"
  -DCMAKE_C_COMPILER_AR:FILEPATH="$native_ar"
  -DCMAKE_CXX_COMPILER_AR:FILEPATH="$native_ar"
  -DCMAKE_C_COMPILER_RANLIB:FILEPATH="$native_ranlib"
  -DCMAKE_CXX_COMPILER_RANLIB:FILEPATH="$native_ranlib"
  -DCMAKE_AR:FILEPATH="$native_ar"
  -DCMAKE_RANLIB:FILEPATH="$native_ranlib"
  -DCMAKE_BUILD_TYPE:STRING=Release
  -DCMAKE_BUILD_RPATH:STRING="$parser_runtime_cmake"
  -DCMAKE_INSTALL_PREFIX:PATH="$build_dir/install"
  -DCMAKE_PREFIX_PATH:PATH="$native_tooling"
  -DCMAKE_C_FLAGS:STRING="$host_cflags"
  -DCMAKE_CXX_FLAGS:STRING="$host_cxxflags"
  -DCMAKE_EXE_LINKER_FLAGS:STRING="$host_ldflags -Wl,--dynamic-linker=$parser_interpreter"
  -DLLVM_DIR:PATH="$llvm_dir"
  -DClang_DIR:PATH="$clang_dir"
  -DCLANG_RESOURCE_DIR:PATH="$clang_resource_dir"
  -DFEX_NATIVE_THUNKGEN_FEX_SOURCE:PATH="$fex_source"
)

if [[ $cc_kind == Clang ]]; then
  cmake_args+=("-DCMAKE_C_COMPILER_TARGET:STRING=$host_triple")
fi
if [[ $cxx_kind == Clang ]]; then
  cmake_args+=("-DCMAKE_CXX_COMPILER_TARGET:STRING=$host_triple")
fi
if [[ -n $host_openssl_crypto ]]; then
  cmake_args+=("-DOPENSSL_CRYPTO_LIBRARY:FILEPATH=$host_openssl_crypto")
fi
if [[ $parser_layout == llvm-in-clang-cpp ]]; then
  cmake_args+=("-DFEX_NATIVE_PARSER_LINK_PATH:STRING=$parser_runtime_colon")
fi

if [[ $build_mode == top-level ]]; then
  cmake_args+=(
    -DBUILD_THUNKS:BOOL=ON
    -DBUILD_FEXCONFIG:BOOL=OFF
    -DBUILD_FEX_LINUX_TESTS:BOOL=OFF
    "-DENABLE_X86_HOST_DEBUG:BOOL=$enable_x86_debug"
    -DENABLE_CCACHE:BOOL=OFF
    -DENABLE_FEX_ALLOCATOR:BOOL=OFF
    -DENABLE_JEMALLOC_GLIBC_ALLOC:BOOL=OFF
    -DENABLE_GDB_SYMBOLS:BOOL=OFF
    -DENABLE_LTO:BOOL=OFF
    -DENABLE_CLANG_THUNKS:BOOL=OFF
    -DFEX_HOST_THUNK_LIBRARIES:STRING=
  )
fi

cmake "${cmake_args[@]}"

if [[ $parser_layout == llvm-in-clang-cpp ]]; then
  mapfile -t cmake_parser_inputs <"$cmake_build_dir/native-parser-inputs.txt"
  if [[ ${#cmake_parser_inputs[@]} != 2 ||
        $(realpath -e -- "${cmake_parser_inputs[0]}") != "$(realpath -e -- "$parser_clang_library")" ]]; then
    printf 'CMake clang-cpp target does not match the selected parser library: %s\n' "$parser_clang_library" >&2
    exit 2
  fi
  if [[ -n $host_openssl_crypto && $(realpath -e -- "${cmake_parser_inputs[1]}") != "$host_openssl_crypto" ]]; then
    printf 'CMake OpenSSL Crypto target does not match the requested library: %s\n' "$host_openssl_crypto" >&2
    exit 2
  fi
fi

cmake --build "$cmake_build_dir" --target thunkgen --parallel "$jobs"

if [[ ! -x $thunkgen || -d $thunkgen ]]; then
  printf 'expected native thunkgen executable is missing: %s\n' "$thunkgen" >&2
  exit 1
fi

thunkgen_description="$(file -b -- "$thunkgen")"
case "$host_arch:$thunkgen_description" in
x86_64:*"ELF 64-bit"*"x86-64"* | amd64:*"ELF 64-bit"*"x86-64"* | \
aarch64:*"ELF 64-bit"*"ARM aarch64"* | arm64:*"ELF 64-bit"*"ARM aarch64"*) ;;
*)
  printf 'built thunkgen is not a native ELF for host %s: %s\n' "$host_arch" "$thunkgen_description" >&2
  exit 1
  ;;
esac

readelf -h "$thunkgen" | grep -Eq 'Class:[[:space:]]+ELF64' || {
  printf 'built thunkgen is not ELF64: %s\n' "$thunkgen" >&2
  exit 1
}

thunkgen_interpreter="$(read_elf_interpreter "$thunkgen")"
if [[ $thunkgen_interpreter != "$parser_interpreter" ]]; then
  printf 'thunkgen uses a different ELF interpreter: expected %s, got %s\n' \
    "$parser_interpreter" "${thunkgen_interpreter:-missing PT_INTERP}" >&2
  exit 1
fi
thunkgen_search_path="$(read_elf_search_path "$thunkgen")"
for runtime_path in "${parser_runtime_paths[@]}"; do
  case ":$thunkgen_search_path:" in
  *":$runtime_path:"*) ;;
  *)
    printf 'thunkgen RUNPATH omits parser runtime directory: %s\n' "$runtime_path" >&2
    exit 1
    ;;
  esac
done

thunkgen_cli=("$thunkgen")
if [[ $parser_layout == llvm-in-clang-cpp ]]; then
  clean_loader_env=(env -u LD_LIBRARY_PATH -u LD_PRELOAD -u LD_AUDIT)
  thunkgen_cli=("${clean_loader_env[@]}" "$thunkgen")
  loader_libraries="$("${clean_loader_env[@]}" "$parser_interpreter" --list "$thunkgen")"
  if awk '
    { name = $1; sub(/^.*\//, "", name) }
    name ~ /^libLLVM.*\.so([.]|$)/ { found = 1 }
    END { exit !found }
  ' <<<"$loader_libraries"; then
    printf 'bundled LLVM parser unexpectedly loads a separate LLVM DSO\n' >&2
    exit 1
  fi
  for expected in "$parser_clang_library" "${cmake_parser_inputs[1]}"; do
    # CMake may have linked Crypto statically. Shared inputs must be resolved
    # to the exact same file by the parser's own runtime loader.
    if [[ $expected == *.a ]]; then
      continue
    fi
    soname="$(read_elf_soname "$expected")"
    actual="$(awk -v name="$soname" '$1 == name && $2 == "=>" { print $3 }' <<<"$loader_libraries")"
    if [[ -z $actual || $(realpath -e -- "$actual") != "$(realpath -e -- "$expected")" ]]; then
      printf 'thunkgen loader did not resolve the CMake library: %s (%s)\n' \
        "$expected" "${actual:-missing}" >&2
      exit 1
    fi
  done
fi

# Reaching main verifies the binary loads its Clang/LLVM shared-library closure.
# The no-argument path intentionally exits with usage status; no generator
# output or header parse is claimed by this build-only check.
usage_log="$cmake_build_dir/thunkgen-usage-check.log"
if "${thunkgen_cli[@]}" >"$usage_log" 2>&1; then
  printf 'thunkgen unexpectedly accepted an empty argument list\n' >&2
  exit 1
fi
if ! grep -Fq 'Usage:' "$usage_log"; then
  printf 'native thunkgen failed before reaching its CLI (see %s)\n' "$usage_log" >&2
  sed -n '1,40p' "$usage_log" >&2
  exit 1
fi

printf 'Built native thunkgen: %s\n' "$thunkgen"
printf 'Native ELF: %s\n' "$thunkgen_description"
printf 'thunkgen CLI check: reached usage path (log %s)\n' "$usage_log"
