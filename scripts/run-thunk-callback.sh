#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
fex_build=""
sdk_root=""
runtime_assets=""
kernel_js=""
host_thunkgen=""
work_dir="${FEX_THUNK_CALLBACK_WORK_DIR:-/tmp/fex-thunk-callback-work}"
package_dir="${FEX_THUNK_CALLBACK_PACKAGE_DIR:-/tmp/fex-thunk-callback-package}"
base_guest_rootfs=""
timeout_seconds=300

usage() {
  cat <<'EOF'
Usage: run-thunk-callback.sh --fex-build PATH --sdk-root PATH \
                             --runtime-assets PATH --kernel-js PATH \
                             --host-thunkgen PATH --work-dir EMPTY \
                             [--package-dir EMPTY] [--guest-rootfs BASE] \
                             [--timeout-seconds COUNT]

Generate private guest/host thunk wrappers for an ordinary typed callback,
build the Wasm implementation and host thunk against the supplied normal FEX
build artifacts, then run a static-PIE x86-64 guest through run-linux-fex.sh.
The guest callback performs x86 arithmetic, returns to the interrupted guest,
and increments a counter checked after the thunked host call.

Run inside the private SDK command environment so the native thunkgen's Nix
runtime and the wasm64 SDK tools are available. GNU_RELRO is disabled for this
NOMMU reference consumer; no RELRO page protection is provided. Build and
package outputs are restricted to distinct children of /tmp.
EOF
}

fail() {
  printf 'run-thunk-callback: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --fex-build | --sdk-root | --runtime-assets | --kernel-js | --host-thunkgen | \
  --work-dir | --package-dir | --guest-rootfs | --timeout-seconds)
    (($# >= 2)) || { usage >&2; exit 2; }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
    --fex-build) fex_build="$value" ;;
    --sdk-root) sdk_root="$value" ;;
    --runtime-assets) runtime_assets="$value" ;;
    --kernel-js) kernel_js="$value" ;;
    --host-thunkgen) host_thunkgen="$value" ;;
    --work-dir) work_dir="$value" ;;
    --package-dir) package_dir="$value" ;;
    --guest-rootfs) base_guest_rootfs="$value" ;;
    --timeout-seconds) timeout_seconds="$value" ;;
    esac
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

for name in fex_build sdk_root runtime_assets kernel_js host_thunkgen; do
  [[ -n ${!name} ]] || fail "required option is missing: --${name//_/-}"
done
[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail '--timeout-seconds must be a positive decimal integer'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail '--timeout-seconds must be greater than zero'

for tool in awk cp find file grep head install mkdir nm od python3 realpath readelf sha256sum sed tr; do
  command -v "$tool" >/dev/null 2>&1 || fail "required host tool is missing: $tool"
done

fex_build="$(realpath -e -- "$fex_build")" || fail 'FEX build directory does not exist'
sdk_root="$(realpath -e -- "$sdk_root")" || fail 'SDK root does not exist'
runtime_assets="$(realpath -e -- "$runtime_assets")" || fail 'runtime assets directory does not exist'
kernel_js="$(realpath -e -- "$kernel_js")" || fail 'kernel JavaScript module does not exist'
host_thunkgen="$(realpath -e -- "$host_thunkgen")" || fail 'host thunkgen does not exist'
work_dir="$(realpath -m -- "$work_dir")"
package_dir="$(realpath -m -- "$package_dir")"
if [[ -n $base_guest_rootfs ]]; then
  base_guest_rootfs="$(realpath -e -- "$base_guest_rootfs")" || fail 'base guest rootfs does not exist'
  [[ -d $base_guest_rootfs && $base_guest_rootfs != / ]] || fail '--guest-rootfs must be a staging directory, not /'
fi

for output_dir in "$work_dir" "$package_dir"; do
  case "$output_dir/" in
  /tmp/*) [[ $output_dir != /tmp ]] || fail 'output directories must be children of /tmp' ;;
  *) fail "output directory must be under /tmp: $output_dir" ;;
  esac
done
case "$work_dir/" in "$package_dir/"*) fail '--work-dir and --package-dir must be separate, non-nested paths' ;; esac
case "$package_dir/" in "$work_dir/"*) fail '--package-dir and --work-dir must be separate, non-nested paths' ;; esac

for output_dir in "$work_dir" "$package_dir"; do
  if [[ -e $output_dir ]]; then
    [[ -d $output_dir ]] || fail "output path is not a directory: $output_dir"
    [[ -z $(find "$output_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || fail "output directory must be empty: $output_dir"
  else
    mkdir -p -- "$output_dir"
  fi
done

cache="$fex_build/CMakeCache.txt"
[[ -s $cache ]] || fail 'FEX CMakeCache.txt is missing'
cache_value() {
  awk -v key="$1" 'index($0, key ":") == 1 { sub(/^[^=]*=/, ""); print; exit }' "$2"
}
fex_source="$(cache_value FEX_SOURCE_DIR "$cache")"
jit_source="$(cache_value WAFEX_JIT_SOURCE_DIR "$cache")"
install_prefix="$(cache_value CMAKE_INSTALL_PREFIX "$cache")"
cached_sdk="$(cache_value WAFEX64_SDK_ROOT "$cache")"
[[ -d $fex_source && -d $jit_source ]] || fail 'FEX or JIT source path is missing from CMakeCache.txt'
[[ $install_prefix == /* ]] || fail 'FEX build cache has no absolute install prefix'
[[ $cached_sdk == "$sdk_root" ]] || fail 'SDK root differs from FEX build CMakeCache.txt'
fex_source="$(realpath -e -- "$fex_source")"
jit_source="$(realpath -e -- "$jit_source")"

wasm_cxx="$sdk_root/bin/wasm-linux-dlopen-c++"
startup_sysroot="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials/startup-sysroot"
thunk_fixture="$script_dir/../test/fixtures/thunk-callback-library"
consumer_fixture="$script_dir/../test/fixtures/elf-thunk-callback.cpp"
rootfs_paths_helper="$script_dir/rootfs_paths.py"
host_args_file="$fex_build/ThunkLibs/HostLibs/thunkgen-wasm-host-clang-args.txt"
provider_stub="$fex_build/ThunkLibs/HostLibs/wasm-runtime-provider/runtime-provider.stub"
provider_allow="$fex_build/ThunkLibs/HostLibs/wasm-runtime-provider/runtime-provider-data-imports.allow"
for input in \
  "$wasm_cxx" "$startup_sysroot" "$fex_source/ThunkLibs/include/common/Host.h" \
  "$fex_source/ThunkLibs/include/common/Guest.h" "$jit_source/Source/Interface/Thunk/CallbackPacker.h" \
  "$jit_source/Source/Tools/LinuxEmulation/ThunkArguments.h" "$host_thunkgen" "$host_args_file" \
  "$provider_stub" "$provider_allow" "$thunk_fixture/api.h" "$thunk_fixture/interface.cpp" \
  "$thunk_fixture/Guest.cpp" "$thunk_fixture/Host.cpp" "$thunk_fixture/implementation.cpp" \
  "$consumer_fixture" "$rootfs_paths_helper"; do
  [[ -e $input ]] || fail "required callback build input is missing: $input"
done

# The host DSO is compiled against the same typed callback ABI as the FEX
# executable. Reject stale/copy-mismatched headers rather than proving a
# callback against a different Signature layout.
for relative in \
  Source/Interface/Thunk/CallbackRegistry.cpp \
  Source/Interface/Thunk/CallbackTrampoline.cpp \
  Source/Interface/Thunk/CallbackRegistry.h \
  Source/Interface/Thunk/CallbackABI.h \
  Source/Interface/Thunk/CallbackPacker.h \
  Source/Interface/Thunk/CallbackTrampoline.h; do
  [[ -f $jit_source/$relative ]] || fail "FEX build source is missing callback ABI input: $relative"
  canonical_hash="$(sha256sum -- "$script_dir/../$relative" | awk '{print $1}')"
  build_hash="$(sha256sum -- "$jit_source/$relative" | awk '{print $1}')"
  [[ $canonical_hash == "$build_hash" ]] || fail "FEX build source has a different callback ABI input: $relative"
  printf 'Callback ABI source match: %s sha256=%s\n' "$relative" "$canonical_hash"
done

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"
[[ -s $fex_binary && -s $fex_server ]] || fail 'FEX or FEXServer artifact is missing from the supplied build'

mkdir -- "$work_dir/gen"
mkdir -- "$work_dir/objects"
gen_guest="$work_dir/gen/thunkgen_guest_libfex_thunk_callback.inl"
gen_host="$work_dir/gen/thunkgen_host_libfex_thunk_callback.inl"
"$host_thunkgen" "$thunk_fixture/interface.cpp" libfex_thunk_callback -guest "$gen_guest" / \
  -- -std=c++20 --target=x86_64-linux-gnu --sysroot / \
  "-isystem$fex_source/ThunkLibs/include" "-I$thunk_fixture"
"$host_thunkgen" "$thunk_fixture/interface.cpp" libfex_thunk_callback -host "$gen_host" / \
  "--host-clang-args-file=$host_args_file" -- -std=c++20 -DARCHITECTURE_wasm64=1 \
  "-isystem$fex_source/ThunkLibs/include" "-I$thunk_fixture"
grep -Fq 'MAKE_CALLBACK_THUNK(callback_0, int (int, int)' "$gen_guest" || fail 'thunkgen did not generate a typed guest callback thunk'
grep -Fq 'FinalizeHostTrampolineForGuestFunction(args->a_0)' "$gen_host" || fail 'host thunk does not finalize the typed callback slot'
grep -Fq 'GuestWrapperForHostFunction<int(uint32_t, uint32_t)' "$gen_host" || fail 'host thunk is missing its callback unpacker'

guest_object="$work_dir/objects/Guest.cpp.o"
host_object="$work_dir/objects/Host.cpp.o"
host_module="$work_dir/libfex_thunk_callback-host.so"
implementation_module="$work_dir/libfex_thunk_callback.so"
consumer="$work_dir/elf-thunk-callback"
host_thunk_dir="$work_dir/HostLibs_64"
mkdir -- "$host_thunk_dir"

cc="${CXX:-g++}"
command -v "$cc" >/dev/null 2>&1 || fail "native x86-64 C++ compiler is missing: $cc"
"$cc" -std=gnu++20 -O2 -Wall -Wextra -fPIE -DGUEST_THUNK_LIBRARY \
  "-I$thunk_fixture" "-I$fex_source/ThunkLibs/include" "-I$work_dir/gen" \
  -c "$thunk_fixture/Guest.cpp" -o "$guest_object"
nm --defined-only "$guest_object" | grep -F 'fexthunks_callback_0' >/dev/null || fail 'guest object lacks the generated callback thunk'
nm --defined-only "$guest_object" | grep -F 'fexthunks_fex_loadlib' >/dev/null || fail 'guest object lacks the host-thunk load bridge'

"$cc" -std=gnu++20 -O2 -Wall -Wextra -Werror -fPIE -static-pie -Wl,-z,norelro \
  -DGUEST_THUNK_LIBRARY "-I$thunk_fixture" "-I$fex_source/ThunkLibs/include" \
  "-I$work_dir/gen" "$consumer_fixture" "$guest_object" -o "$consumer"
consumer_header="$(readelf -h "$consumer")"
grep -Fq 'Class:                             ELF64' <<<"$consumer_header" || fail 'consumer is not ELF64'
grep -Fq 'Machine:                           Advanced Micro Devices X86-64' <<<"$consumer_header" || fail 'consumer is not x86-64'
grep -Fq 'Type:                              DYN (Position-Independent Executable file)' <<<"$consumer_header" || fail 'consumer is not static PIE'
consumer_program_headers="$(readelf -l "$consumer")"
grep -Fq 'INTERP' <<<"$consumer_program_headers" && fail 'consumer unexpectedly has PT_INTERP'
grep -Fq 'GNU_RELRO' <<<"$consumer_program_headers" && fail 'current NOMMU reference consumer unexpectedly has GNU_RELRO'

wasm_target=(--target=wasm64-unknown-linux-musl "--sysroot=$startup_sysroot")
common_wasm_flags=("${wasm_target[@]}" -DARCHITECTURE_wasm64=1 -DHAS_PROGRAM_INVOCATION_NAME=1 \
  -D_LARGEFILE64_SOURCE -DFEX_HAS_PRESERVE_ALL_ATTR=0 '-DFEX_PRESERVE_ALL_ATTR=' \
  "-DGLOBAL_DATA_DIRECTORY=\"$install_prefix/share/fex-emu/\"" \
  "-I$fex_build/ThunkLibs/HostLibs" "-I$fex_source/ThunkLibs/HostLibs" \
  "-I$fex_source/Source" "-I$fex_build/Source" "-I$work_dir/gen" "-I$jit_source/Source" \
  "-I$fex_source/FEXCore/include" "-I$fex_build/include" "-I$fex_source/ThunkLibs/include" \
  "-I$thunk_fixture" -mreference-types -mtail-call -O3 -DNDEBUG -fomit-frame-pointer \
  -std=gnu++20 -fPIC -msimd128 -Wall -fwrapv)

"$wasm_cxx" "${common_wasm_flags[@]}" -c "$thunk_fixture/Host.cpp" -o "$host_object"
"$wasm_cxx" "${common_wasm_flags[@]}" -shared -Wl,-soname,libfex_thunk_callback.so \
  "$thunk_fixture/implementation.cpp" -o "$implementation_module"
"$wasm_cxx" "${common_wasm_flags[@]}" -shared -fuse-ld=lld \
  -Wl,-soname,libfex_thunk_callback-host.so -Xlinker --unresolved-symbols=report-all \
  "$provider_stub" -Xlinker "--allow-undefined-file=$provider_allow" \
  "$host_object" -ldl -o "$host_module"

magic="$(od -An -t x1 -N4 "$implementation_module" | tr -d ' \n')"
[[ $magic == 0061736d ]] || fail 'implementation library is not a Wasm module'
magic="$(od -An -t x1 -N4 "$host_module" | tr -d ' \n')"
[[ $magic == 0061736d ]] || fail 'generated host thunk is not a Wasm module'

generated_config="$fex_build/generated/Config/Config.json"
[[ -s $generated_config ]] || fail 'generated FEX configuration is missing'
host_library_dir="$(python3 - "$generated_config" <<'PY'
import json
import sys

document = json.loads(open(sys.argv[1], encoding="utf-8").read())
found = []
def visit(value):
    if isinstance(value, dict):
        for key, child in value.items():
            if key == "ThunkHostLibs" and isinstance(child, dict):
                default = child.get("Default")
                if isinstance(default, str) and default:
                    found.append(default)
            visit(child)
    elif isinstance(value, list):
        for child in value:
            visit(child)
visit(document)
if len(found) != 1 or not found[0].startswith("/"):
    raise SystemExit("generated config must contain one absolute ThunkHostLibs default")
print(found[0].rstrip("/"))
PY
)" || fail 'cannot read configured HostThunks directory'

package_rootfs="$package_dir/rootfs"
mkdir -- "$package_rootfs"
if [[ -n $base_guest_rootfs ]]; then
  cp -a -- "$base_guest_rootfs/." "$package_rootfs/"
  chmod --reference="$base_guest_rootfs" "$package_rootfs"
fi
install_rootfs_file() {
  local guest_path="$1"
  local source_path="$2"
  local mode="$3"
  local guest_parent="${guest_path%/*}"
  [[ -n $guest_parent ]] || guest_parent=/
  python3 "$rootfs_paths_helper" ensure-dir --root "$package_rootfs" \
    --guest-path "$guest_parent" --mode 0755 >/dev/null || fail "cannot create guest directory for $guest_path"
  python3 "$rootfs_paths_helper" install --root "$package_rootfs" \
    --guest-path "$guest_path" --source "$source_path" --mode "$mode" >/dev/null || fail "cannot stage $guest_path"
}

host_guest_path="$host_library_dir/libfex_thunk_callback-host.so"
implementation_guest_path=/usr/lib/libfex_thunk_callback.so
install_rootfs_file "$host_guest_path" "$host_module" 0755
install_rootfs_file "$implementation_guest_path" "$implementation_module" 0644

expected_stdout="$package_dir/expected.stdout"
printf 'THUNK_CALLBACK_CALL\nTHUNK_CALLBACK_OK\n' >"$expected_stdout"
printf 'FEX build: %s\n' "$fex_build"
printf 'WAFEX_SOFTWARE_MAPPINGS: %s\n' "$(cache_value WAFEX_SOFTWARE_MAPPINGS "$cache")"
printf 'Host thunkgen: %s\n' "$host_thunkgen"
printf 'Generated typed guest callback and host trampoline wrappers from: %s\n' "$thunk_fixture/interface.cpp"
printf 'Host DSO staged at: %s\n' "$host_guest_path"
sha256sum -- "$host_module"
printf 'Wasm implementation staged at: %s\n' "$implementation_guest_path"
sha256sum -- "$implementation_module"
printf 'x86 callback consumer: %s\n' "$consumer"
sha256sum -- "$consumer"
printf 'Reference limitation: GNU_RELRO is disabled; NOMMU memory protection is not provided.\n'

"$script_dir/run-linux-fex.sh" \
  --sdk-root "$sdk_root" \
  --runtime-assets "$runtime_assets" \
  --kernel-js "$kernel_js" \
  --fex-build "$fex_build" \
  --work-dir "$work_dir/runtime" \
  --timeout-seconds "$timeout_seconds" \
  --guest-elf "$consumer" \
  --guest-rootfs "$package_rootfs" \
  --expected-stdout "$expected_stdout" \
  --expected-exit 0
