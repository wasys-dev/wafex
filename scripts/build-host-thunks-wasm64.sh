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
guest_rootfs="${X86_DEV_ROOTFS:-}"
guest_pkg_config_dir="${FEX_GUEST_THUNK_PKG_CONFIG_DIR:-}"
build_dir="${FEX_WASM64_HOST_THUNKS_BUILD_DIR:-/tmp/fex-host-thunks-wasm64-build}"
component="${FEX_WASM64_HOST_THUNK_COMPONENT:-libfex_thunk_test}"
provider=""
import_stub_tool=""
data_imports=()
provider_was_set=false
provider_from_build=false
import_stub_tool_was_set=false
data_imports_were_set=false
build_test_library=false
data_imports_defaulted=false
legacy_sdk_reference_link=false
software_mappings=ON

usage() {
  cat <<'EOF'
Usage: build-host-thunks-wasm64.sh --sdk-root PATH --fex-source PATH \
                                  --host-thunkgen PATH --guest-rootfs PATH \
                                  [--build-dir PATH] [--component NAME] \
                                  [--guest-pkg-config-dir PATH] \
                                  [--provider WASM_MODULE | --provider-from-build] \
                                  [--data-import SYMBOL ...] \
                                  [--import-stub-tool PATH] \
                                  [--legacy-sdk-reference-link] \
                                  [--software-mappings ON|OFF] \
                                  [--build-test-library]

Configure FEX's normal HostLibs CMake path with the Linux64-ABI wasm64 SDK,
then build the selected 64-bit guest host-thunk DSO. The thunkgen executable
must be native to the build machine; the generated host parse is explicitly
targeted at wasm64 Linux64 ABI. The build directory must be under /tmp.
When building libdrm thunks without host-installed libdrm development files,
stage them with stage-guest-thunk-libdrm.sh and pass its pkgconfig directory
through --guest-pkg-config-dir. This overlay is added only to this script's
PKG_CONFIG_PATH; the x86 guest sysroot remains X86_DEV_ROOTFS.
When --provider is supplied, it must be a full FEX runtime module. The
--provider-from-build form first builds the runtime target in this build tree,
then configures HostLibs against that exact Bin/FEX module. Provider function
exports are checked against the generated LLD #STUB; each --data-import names
one exact provider global. The data-import option may be repeated. For
libfex_thunk_test only, the current SDK's three libc++ exception globals are
the default allowlist. If the SDK has no import-stub wrapper, the repository's
explicit linux-wasm-builder write-import-stub.py tool is used when present;
otherwise pass --import-stub-tool. --build-test-library also builds the real
Wasm implementation module in this same build tree. The optional
--legacy-sdk-reference-link path compiles the normal CMake object target and
links it with a private copy of the SDK response file; the normal CMake final
link remains the default. --software-mappings controls this private runtime
profile and defaults to ON; both configure phases use the same value.

Available components: libasound, libdrm, libfex_thunk_test, libvulkan,
libwayland-client, libEGL, libGL, libcuda.
EOF
}

while (($#)); do
  case "$1" in
  --sdk-root | --fex-source | --host-thunkgen | --guest-rootfs | --build-dir | --component | --software-mappings | --guest-pkg-config-dir)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --sdk-root) sdk_root="$2" ;;
    --fex-source) fex_source="$2" ;;
    --host-thunkgen) host_thunkgen="$2" ;;
    --guest-rootfs) guest_rootfs="$2" ;;
    --build-dir) build_dir="$2" ;;
    --component) component="$2" ;;
    --software-mappings) software_mappings="$2" ;;
    --guest-pkg-config-dir) guest_pkg_config_dir="$2" ;;
    esac
    shift 2
    ;;
  --provider | --data-import | --import-stub-tool)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --provider)
      provider="$2"
      provider_was_set=true
      ;;
    --data-import)
      data_imports+=("$2")
      data_imports_were_set=true
      ;;
    --import-stub-tool)
      import_stub_tool="$2"
      import_stub_tool_was_set=true
      ;;
    esac
    shift 2
    ;;
  --provider-from-build)
    provider_from_build=true
    shift
    ;;
  --legacy-sdk-reference-link)
    legacy_sdk_reference_link=true
    shift
    ;;
  --build-test-library)
    build_test_library=true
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

case "$software_mappings" in
ON | OFF) ;;
*)
  printf 'invalid --software-mappings value: %s (expected ON or OFF)\n' "$software_mappings" >&2
  exit 2
  ;;
esac

for required in sdk_root fex_source host_thunkgen guest_rootfs; do
  if [[ -z ${!required} ]]; then
    printf 'required argument is missing: --%s\n' "${required//_/-}" >&2
    usage >&2
    exit 2
  fi
done

if [[ $provider_was_set == true && $provider_from_build == true ]]; then
  printf '%s\n' '--provider and --provider-from-build are mutually exclusive' >&2
  exit 2
fi
if [[ $data_imports_were_set == true && $provider_was_set == false && $provider_from_build == false ]]; then
  printf '%s\n' '--data-import requires --provider or --provider-from-build' >&2
  exit 2
fi
if [[ $import_stub_tool_was_set == true && $provider_was_set == false && $provider_from_build == false ]]; then
  printf '%s\n' '--import-stub-tool requires --provider or --provider-from-build' >&2
  exit 2
fi

case "$component" in
libasound | libdrm | libfex_thunk_test | libvulkan | libwayland-client | libEGL | libGL | libcuda) ;;
*)
  printf 'unsupported host-thunk component: %s\n' "$component" >&2
  usage >&2
  exit 2
  ;;
esac

if [[ $component == libfex_thunk_test && $data_imports_were_set == false && \
  ( $provider_was_set == true || $provider_from_build == true ) ]]; then
  data_imports=(
    _ZTISt12out_of_range
    _ZTVSt12out_of_range
    _ZTISt20bad_array_new_length
  )
  data_imports_defaulted=true
fi

declare -A seen_data_imports=()
for symbol in "${data_imports[@]}"; do
  if [[ -z $symbol || $symbol == *';'* || $symbol == *$'\n'* || $symbol == *[[:space:]]* ]]; then
    printf 'invalid --data-import symbol: %q\n' "$symbol" >&2
    exit 2
  fi
  if [[ ${seen_data_imports[$symbol]+present} ]]; then
    printf 'duplicate --data-import symbol: %s\n' "$symbol" >&2
    exit 2
  fi
  seen_data_imports[$symbol]=1
done

for command_name in cmake ninja realpath file uname python3 sha256sum grep sed tail od tr; do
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
if [[ -n $guest_pkg_config_dir ]]; then
  guest_pkg_config_dir="$(realpath -e -- "$guest_pkg_config_dir")"
  if [[ ! -d $guest_pkg_config_dir || ! -f $guest_pkg_config_dir/libdrm.pc ]]; then
    printf 'guest pkg-config overlay must contain libdrm.pc: %s\n' "$guest_pkg_config_dir" >&2
    exit 2
  fi
  if [[ ! -f "${guest_pkg_config_dir%/}/../root/usr/include/xf86drm.h" ]]; then
    printf 'guest pkg-config overlay has no adjacent staged xf86drm.h: %s\n' "$guest_pkg_config_dir" >&2
    exit 2
  fi
  command -v pkg-config >/dev/null || {
    printf '%s\n' 'required command is missing: pkg-config' >&2
    exit 2
  }
  export PKG_CONFIG_PATH="$guest_pkg_config_dir${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  printf 'Guest package overlay: %s\n' "$guest_pkg_config_dir"
  printf 'Guest libdrm pkg-config version: %s\n' "$(pkg-config --modversion libdrm)"
  printf 'Guest libdrm pkg-config cflags: %s\n' "$(pkg-config --cflags libdrm)"
fi
if [[ $provider_was_set == true ]]; then
  provider="$(realpath -e -- "$provider")"
  if [[ ! -f $provider || -d $provider ]]; then
    printf 'provider must name an existing wasm module: %s\n' "$provider" >&2
    exit 2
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
  printf 'FEX source is missing the normal wasm64 CMake entry: %s\n' "$fex_source" >&2
  exit 2
fi
if [[ ! -d "$guest_rootfs/usr/include" && ! -d "$guest_rootfs/include" ]]; then
  printf 'guest x86 sysroot has no include directory: %s\n' "$guest_rootfs" >&2
  exit 2
fi
if [[ ! -x "$host_thunkgen" || -d "$host_thunkgen" ]]; then
  printf 'host thunkgen is missing or not executable: %s\n' "$host_thunkgen" >&2
  exit 2
fi

thunkgen_description="$(file -b -- "$host_thunkgen")"
host_arch="$(uname -m)"
case "$host_arch:$thunkgen_description" in
x86_64:*"ELF 64-bit"*"x86-64"* | amd64:*"ELF 64-bit"*"x86-64"*) ;;
aarch64:*"ELF 64-bit"*"ARM aarch64"* | arm64:*"ELF 64-bit"*"ARM aarch64"*) ;;
*)
  printf 'thunkgen is not a native ELF for build machine %s: %s\n' "$host_arch" "$thunkgen_description" >&2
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
  if [[ ! -x "$tool" || -d "$tool" ]]; then
    printf 'required SDK tool is missing or not executable: %s\n' "$tool" >&2
    exit 2
  fi
done
if [[ $provider_was_set == true || $provider_from_build == true ]]; then
  if [[ $import_stub_tool_was_set == true ]]; then
    import_stub_tool="$(realpath -e -- "$import_stub_tool")"
  elif [[ -x "$sdk_bin/wasm-linux-write-import-stub" ]]; then
    import_stub_tool="$(realpath -e -- "$sdk_bin/wasm-linux-write-import-stub")"
  else
    public_import_stub_tool="$script_dir/../../linux-wasm-builder/sources/distro/distro/sdk/write-import-stub.py"
    if [[ -x $public_import_stub_tool ]]; then
      import_stub_tool="$(realpath -e -- "$public_import_stub_tool")"
    else
      printf 'no executable import-stub tool found; pass --import-stub-tool explicitly (SDK path checked: %s/bin/wasm-linux-write-import-stub)\n' "$sdk_root" >&2
      exit 2
    fi
  fi
  if [[ ! -f $import_stub_tool || ! -x $import_stub_tool ]]; then
    printf 'import-stub tool must be an executable file: %s\n' "$import_stub_tool" >&2
    exit 2
  fi
fi
for material in "$startup_sysroot" "$compiler_config" "$cxx_config" "$linker_response"; do
  if [[ ! -e "$material" ]]; then
    printf 'required Linux64-ABI SDK material is missing: %s\n' "$material" >&2
    exit 2
  fi
done
for config in "$compiler_config" "$cxx_config"; do
  if ! grep -Fq -- '--target=wasm64-unknown-linux-musl' "$config" || ! grep -Fq -- '-mabi=linux64' "$config"; then
    printf 'SDK compiler configuration is not a Linux64-ABI wasm64 profile: %s\n' "$config" >&2
    exit 2
  fi
done

memory_pages="$(python3 - "$linker_response" <<'PY'
import pathlib
import re
import sys

tokens = []
for line in pathlib.Path(sys.argv[1]).read_text().splitlines():
    token = line.strip()
    if len(token) >= 2 and token[0] in "'\"" and token[-1] == token[0]:
        token = token[1:-1]
    if token == "--max-memory" or token.startswith("--max-memory="):
        if not re.fullmatch(r"--max-memory=[1-9][0-9]*", token):
            raise SystemExit(f"invalid SDK --max-memory token: {line}")
        tokens.append(int(token.split("=", 1)[1]))
if len(tokens) != 1:
    raise SystemExit("SDK linker response must contain exactly one --max-memory=<bytes> token")
if tokens[0] % 65536 != 0:
    raise SystemExit("SDK maximum memory is not an integral number of 64-KiB pages")
print(tokens[0] // 65536)
PY
)"

component_target="${component#lib}-host-64"
host_thunk_output="$build_dir/HostLibs_64/lib${component#lib}-host.so"
if [[ $build_test_library == true && $component != libfex_thunk_test ]]; then
  printf '%s\n' '--build-test-library is only valid with --component libfex_thunk_test' >&2
  exit 2
fi
if [[ $legacy_sdk_reference_link == true && $component != libfex_thunk_test ]]; then
  printf '%s\n' '--legacy-sdk-reference-link is currently limited to --component libfex_thunk_test' >&2
  exit 2
fi
if [[ $legacy_sdk_reference_link == true && $provider_was_set == false && $provider_from_build == false ]]; then
  printf '%s\n' '--legacy-sdk-reference-link requires --provider or --provider-from-build' >&2
  exit 2
fi

printf 'FEX source: %s\n' "$fex_source"
printf 'Linux64-ABI SDK: %s\n' "$sdk_root"
printf 'Native thunkgen (%s): %s\n' "$host_arch" "$host_thunkgen"
printf 'Guest x86 sysroot: %s\n' "$guest_rootfs"
printf 'Component: %s (target %s)\n' "$component" "$component_target"
printf 'SDK maximum memory: %s pages\n' "$memory_pages"
printf 'Software mappings profile: %s\n' "$software_mappings"
printf 'Build output: %s\n' "$build_dir"
printf 'SDK fingerprint inputs (sha256):\n'
sha256sum -- "$compiler_config" "$cxx_config" "$linker_response" "$sdk_bin/wasm-linux-dlopen-cc" "$sdk_bin/wasm-linux-dlopen-c++"
if [[ $provider_from_build == true ]]; then
  printf 'Provider mode: build the FEX runtime from this tree before configuring HostLibs\n'
elif [[ $provider_was_set == true ]]; then
  printf 'Requested provider: %s\n' "$provider"
  printf 'Requested provider sha256: '
  sha256sum -- "$provider"
fi
if [[ $provider_was_set == true || $provider_from_build == true ]]; then
  if [[ $data_imports_defaulted == true ]]; then
    printf 'Data imports: component-specific default (%s)\n' "${data_imports[*]}"
  else
    printf 'Data imports: %s\n' "${data_imports[*]:-<none>}"
  fi
  printf 'Import-stub tool: %s\n' "$import_stub_tool"
  printf 'Import-stub tool sha256: '
  sha256sum -- "$import_stub_tool"
fi

# THUNKGEN_HOST_FLAGS is consumed only by FEX's host-side libclang parse.
# Keep the x86 guest sysroot in X86_DEV_ROOTFS and the wasm64 Linux64 ABI in
# the separate host parse arguments; neither toolchain's headers are mixed.
configure_host_build() {
  local data_imports_cache=""
  local -a cmake_args=(
    -S "$fex_source" -B "$build_dir" -G Ninja
    -DCMAKE_TOOLCHAIN_FILE:FILEPATH="$fex_source/Data/CMake/toolchain_wasm64.cmake"
    -DFEX_WASM64_SDK_ROOT:PATH="$sdk_root"
    -DFEX_WASM_MAX_MEMORY_PAGES:STRING="$memory_pages"
    -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen"
    -DFEX_THUNKGEN_HOST_FLAGS:STRING=-mabi=linux64
    -DFEX_HOST_THUNK_LIBRARIES:STRING="$component"
    -DFEX_WASM_JIT_SOURCE_DIR:PATH="$script_dir/.."
    -DX86_DEV_ROOTFS:PATH="$guest_rootfs"
    -DCMAKE_BUILD_TYPE:STRING=Release
    -DCMAKE_INSTALL_PREFIX:PATH="$build_dir/install"
    -DBUILD_TESTING:BOOL=OFF
    -DBUILD_FEX_LINUX_TESTS:BOOL=ON
    -DBUILD_FEXCONFIG:BOOL=OFF
    -DBUILD_THUNKS:BOOL=ON
    "-DFEX_WASM_SOFTWARE_MAPPINGS:BOOL=$software_mappings"
  )

  if [[ $provider_was_set == true ]]; then
    cmake_args+=("-DFEX_WASM_HOST_THUNK_PROVIDER:FILEPATH=$provider")
    if ((${#data_imports[@]})); then
      printf -v data_imports_cache '%s;' "${data_imports[@]}"
      data_imports_cache="${data_imports_cache%;}"
    fi
    cmake_args+=("-DFEX_WASM_HOST_THUNK_DATA_IMPORTS:STRING=$data_imports_cache")
    cmake_args+=("-DFEX_WASM_IMPORT_STUB_TOOL:FILEPATH=$import_stub_tool")
  else
    # Clear cached provider state during the runtime-only phase.
    cmake_args+=(
      "-DFEX_WASM_HOST_THUNK_PROVIDER:FILEPATH="
      "-DFEX_WASM_HOST_THUNK_DATA_IMPORTS:STRING="
      "-DFEX_WASM_IMPORT_STUB_TOOL:FILEPATH="
    )
  fi

  THUNKGEN_EXTRA_FLAGS= cmake "${cmake_args[@]}"
}

preflight_provider() {
  local preflight_dir="$build_dir/provider-preflight"
  local -a args=(
    --import-stub-tool "$import_stub_tool"
    --provider "$provider"
    --stub-output "$preflight_dir/FEX.provider.stub"
    --allow-output "$preflight_dir/provider-data-imports.allow"
  )
  for symbol in "${data_imports[@]}"; do
    args+=(--data-import "$symbol")
  done
  python3 "$script_dir/prepare-thunk-provider.py" "${args[@]}"
}

validate_test_library() {
  local library="$build_dir/ThunkLibs/HostLibs/libfex_thunk_test.so"
  if [[ ! -f $library ]]; then
    printf 'expected Wasm implementation library is missing: %s\n' "$library" >&2
    return 1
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
}

if [[ $provider_from_build == true ]]; then
  printf 'Phase: configure runtime provider build\n'
  configure_host_build
  printf 'Phase: build FEX runtime provider\n'
  cmake --build "$build_dir" --target FEX --parallel 2
  if [[ -f "$build_dir/Bin/wafex" && ! -d "$build_dir/Bin/wafex" ]]; then
    provider="$build_dir/Bin/wafex"
  else
    provider="$build_dir/Bin/FEX"
  fi
  if [[ ! -f $provider || -d $provider ]]; then
    printf 'FEX provider target did not produce the expected wasm module: %s\n' "$provider" >&2
    exit 1
  fi
  provider_was_set=true
  printf 'Built provider: %s\n' "$provider"
  printf 'Built provider sha256: '
  sha256sum -- "$provider"
fi

if [[ $provider_was_set == true ]]; then
  preflight_provider
fi

printf 'Phase: configure normal FEX HostLibs target\n'
configure_host_build

configured_provider="$(sed -n 's/^FEX_WASM_HOST_THUNK_PROVIDER:FILEPATH=//p' "$build_dir/CMakeCache.txt" | tail -n 1)"
configured_data_imports="$(sed -n 's/^FEX_WASM_HOST_THUNK_DATA_IMPORTS:STRING=//p' "$build_dir/CMakeCache.txt" | tail -n 1)"
configured_import_stub_tool="$(sed -n 's/^FEX_WASM_IMPORT_STUB_TOOL:FILEPATH=//p' "$build_dir/CMakeCache.txt" | tail -n 1)"
if [[ -n $configured_provider ]]; then
  printf 'Configured provider: %s\n' "$configured_provider"
  printf 'Configured provider sha256: '
  sha256sum -- "$configured_provider"
fi
printf 'Configured data imports: %s\n' "${configured_data_imports:-<none>}"
printf 'Configured import-stub tool: %s\n' "${configured_import_stub_tool:-<not configured>}"
if [[ -n $configured_import_stub_tool && -f $configured_import_stub_tool ]]; then
  printf 'Configured import-stub tool sha256: '
  sha256sum -- "$configured_import_stub_tool"
fi

if [[ $legacy_sdk_reference_link == true ]]; then
  legacy_reference_dir="$build_dir/legacy-sdk-reference"
  host_object_target="ThunkLibs/HostLibs/CMakeFiles/${component_target}.dir/__/libfex_thunk_test/Host.cpp.o"
  printf 'Legacy SDK reference mode: standard host object only (%s)\n' "$host_object_target"
  printf 'Phase: build host-thunk object\n'
  cmake --build "$build_dir" --target "$host_object_target" --parallel 2
  host_link_args=(
    --build-dir "$build_dir"
    --provider "$provider"
    --output-dir "$legacy_reference_dir/host-thunk"
    --output-module "$host_thunk_output"
  )
  for symbol in "${data_imports[@]}"; do
    host_link_args+=(--data-import "$symbol")
  done
  printf 'Phase: reference-link host thunk from the generated CMake command\n'
  python3 "$script_dir/link-thunk-host-reference.py" "${host_link_args[@]}"
else
  printf 'Phase: build %s\n' "$component_target"
  cmake --build "$build_dir" --target "$component_target" --parallel 2
fi
if [[ ! -f $host_thunk_output ]]; then
  printf 'expected linked host thunk is missing: %s\n' "$host_thunk_output" >&2
  exit 1
fi
host_magic="$(od -An -t x1 -N4 "$host_thunk_output" | tr -d ' \n')"
if [[ $host_magic != 0061736d ]]; then
  printf 'host thunk output is not a WebAssembly module: %s\n' "$host_thunk_output" >&2
  file "$host_thunk_output" >&2
  exit 1
fi
printf 'Built linked host thunk: %s\n' "$host_thunk_output"
file "$host_thunk_output"
sha256sum -- "$host_thunk_output"

if [[ $build_test_library == true ]]; then
  if [[ $legacy_sdk_reference_link == true ]]; then
    test_library_object_target="ThunkLibs/HostLibs/CMakeFiles/fex_thunk_test.dir/__/libfex_thunk_test/lib.cpp.o"
    test_library_output="$build_dir/ThunkLibs/HostLibs/libfex_thunk_test.so"
    printf 'Phase: build implementation object (%s)\n' "$test_library_object_target"
    cmake --build "$build_dir" --target "$test_library_object_target" --parallel 2
    printf 'Phase: reference-link real Wasm implementation with a private response copy\n'
    python3 "$script_dir/link-thunk-host-reference.py" \
      --implementation-library-reference-link \
      --build-dir "$build_dir" \
      --output-dir "$legacy_reference_dir/test-library" \
      --output-module "$test_library_output"
  else
    printf 'Phase: build real Wasm thunk-test implementation\n'
    cmake --build "$build_dir" --target fex_thunk_test --parallel 2
  fi
  validate_test_library
  file "$build_dir/ThunkLibs/HostLibs/libfex_thunk_test.so"
  sha256sum -- "$build_dir/ThunkLibs/HostLibs/libfex_thunk_test.so"
fi

printf 'Built %s for the wasm64 Linux64-ABI host in %s\n' "$component" "$build_dir"
