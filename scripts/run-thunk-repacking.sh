#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
fex_build=""
guest_build_dir=""
sdk_root=""
runtime_assets=""
kernel_js=""
work_dir=""
package_dir="${FEX_THUNK_REPACKING_PACKAGE_DIR:-/tmp/fex-thunk-repacking-package}"
base_guest_rootfs=""
timeout_seconds=300

usage() {
  cat <<'EOF'
Usage: run-thunk-repacking.sh --fex-build PATH --guest-build-dir PATH \
                              --sdk-root PATH --runtime-assets PATH \
                              --kernel-js PATH --work-dir EMPTY \
                              [--package-dir EMPTY] [--guest-rootfs BASE] \
                              [--timeout-seconds COUNT]

Builds and runs a static-PIE x86-64 consumer against the existing normal
libfex_thunk_test Guest.cpp.o and the FEX host thunk artifacts. The fixture
covers by-value layout conversion, pointer input/output repacking, custom
repacking, and differing guest/host enum width.

The runner writes only beneath its /tmp package/work directories. The FEX and
GuestLibs build trees are read-only. GNU_RELRO is disabled for the current
NOMMU reference consumer; no RELRO page protection is provided.
EOF
}

fail() {
  printf 'run-thunk-repacking: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --fex-build | --guest-build-dir | --sdk-root | --runtime-assets | \
  --kernel-js | --work-dir | --package-dir | --guest-rootfs | --timeout-seconds)
    (($# >= 2)) || { usage >&2; exit 2; }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
    --fex-build) fex_build="$value" ;;
    --guest-build-dir) guest_build_dir="$value" ;;
    --sdk-root) sdk_root="$value" ;;
    --runtime-assets) runtime_assets="$value" ;;
    --kernel-js) kernel_js="$value" ;;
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

for name in fex_build guest_build_dir sdk_root runtime_assets kernel_js work_dir; do
  [[ -n ${!name} ]] || fail "required option is missing: --${name//_/-}"
done
[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail '--timeout-seconds must be positive'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail '--timeout-seconds must be greater than zero'

for tool in realpath file od tr sha256sum sed head grep python3 cp chmod mkdir find awk nm readelf; do
  command -v "$tool" >/dev/null 2>&1 || fail "required host tool is missing: $tool"
done

fex_build="$(realpath -e -- "$fex_build")" || fail 'FEX build directory does not exist'
guest_build_dir="$(realpath -e -- "$guest_build_dir")" || fail 'GuestLibs build directory does not exist'
sdk_root="$(realpath -e -- "$sdk_root")" || fail 'SDK root does not exist'
runtime_assets="$(realpath -e -- "$runtime_assets")" || fail 'runtime assets directory does not exist'
kernel_js="$(realpath -e -- "$kernel_js")" || fail 'kernel JavaScript module does not exist'
work_dir="$(realpath -m -- "$work_dir")"
package_dir="$(realpath -m -- "$package_dir")"
if [[ -n $base_guest_rootfs ]]; then
  base_guest_rootfs="$(realpath -e -- "$base_guest_rootfs")" || fail 'base guest rootfs does not exist'
  [[ -d $base_guest_rootfs && $base_guest_rootfs != / ]] || fail '--guest-rootfs must be a staging directory, not /'
fi

for output_dir in "$work_dir" "$package_dir"; do
  case "$output_dir/" in
  /tmp/*) [[ $output_dir != /tmp ]] || fail 'output directories must be children of /tmp' ;;
  *) fail "output directories must be under /tmp: $output_dir" ;;
  esac
done
case "$work_dir/" in "$package_dir/"*) fail '--work-dir and --package-dir must be separate, non-nested paths' ;; esac
case "$package_dir/" in "$work_dir/"*) fail '--package-dir and --work-dir must be separate, non-nested paths' ;; esac

fex_cache="$fex_build/CMakeCache.txt"
guest_cache="$guest_build_dir/CMakeCache.txt"
[[ -s $fex_cache && -s $guest_cache ]] || fail 'FEX or GuestLibs CMakeCache.txt is missing'
cache_value() {
  awk -v key="$1" 'index($0, key ":") == 1 { sub(/^[^=]*=/, ""); print; exit }' "$2"
}
install_prefix="$(cache_value CMAKE_INSTALL_PREFIX "$fex_cache")"
fex_source="$(cache_value FEX_SOURCE_DIR "$fex_cache")"
software_mappings="$(cache_value FEX_WASM_SOFTWARE_MAPPINGS "$fex_cache")"
guest_source="$(cache_value FEX_PROJECT_SOURCE_DIR "$guest_cache")"
[[ $install_prefix == /* ]] || fail 'FEX build cache has no absolute CMAKE_INSTALL_PREFIX'
[[ -d $fex_source && -d $guest_source ]] || fail 'FEX source path is missing from a build cache'
fex_source="$(realpath -e -- "$fex_source")"
guest_source="$(realpath -e -- "$guest_source")"
case "$software_mappings" in
ON | OFF) ;;
*) fail "FEX_WASM_SOFTWARE_MAPPINGS is not recorded as ON/OFF: ${software_mappings:-<missing>}" ;;
esac

host_thunk="$fex_build/HostLibs_64/libfex_thunk_test-host.so"
implementation_module="$fex_build/ThunkLibs/HostLibs/libfex_thunk_test.so"
fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"
for artifact in "$host_thunk" "$implementation_module" "$fex_binary" "$fex_server"; do
  [[ -s $artifact ]] || fail "required FEX thunk/runtime artifact is missing: $artifact"
done
assert_wasm_module() {
  local artifact="$1"
  local magic
  magic="$(od -An -t x1 -N4 "$artifact" | tr -d ' \n')"
  [[ $magic == 0061736d ]] || fail "expected a Wasm module: $artifact"
}
assert_wasm_module "$host_thunk"
assert_wasm_module "$implementation_module"

generated_config="$fex_build/generated/Config/Config.json"
host_install_script="$fex_build/ThunkLibs/HostLibs/cmake_install.cmake"
rootfs_paths_helper="$script_dir/rootfs_paths.py"
for input in "$generated_config" "$host_install_script" "$rootfs_paths_helper"; do
  [[ -s $input ]] || fail "required runtime packaging metadata is missing: $input"
done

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

host_install_path="$(python3 - "$host_install_script" "$host_thunk" <<'PY'
import os
import re
import sys

script, artifact = sys.argv[1:]
pattern = re.compile(r'file\(INSTALL DESTINATION "([^"]+)" TYPE SHARED_LIBRARY FILES "([^"]+)"\)')
destinations = []
for line in open(script, encoding="utf-8"):
    match = pattern.search(line)
    if match and os.path.normpath(match.group(2)) == os.path.normpath(artifact):
        destinations.append(os.path.normpath(os.path.join(match.group(1), os.path.basename(artifact))))
if len(destinations) != 1:
    raise SystemExit("expected one install rule for the 64-bit host thunk")
print(destinations[0])
PY
)" || fail 'cannot read host thunk install rule'
[[ $host_install_path == "$host_library_dir/libfex_thunk_test-host.so" ]] || \
  fail 'generated HostThunks config path disagrees with the real CMake install rule'

if ! python3 - "$fex_source" "$guest_source" "$guest_build_dir" <<'PY'
import glob
import hashlib
import os
import sys

host_source, guest_source, build = sys.argv[1:]
abi_inputs = (
    "ThunkLibs/libfex_thunk_test/Guest.cpp",
    "ThunkLibs/libfex_thunk_test/api.h",
    "ThunkLibs/libfex_thunk_test/libfex_thunk_test_interface.cpp",
    "ThunkLibs/include/common/Guest.h",
    "ThunkLibs/include/common/PackedArguments.h",
    "ThunkLibs/include/common/GeneratorInterface.h",
)
for relative in abi_inputs:
    paths = (os.path.join(host_source, relative), os.path.join(guest_source, relative))
    try:
        hashes = [hashlib.sha256(open(path, "rb").read()).hexdigest() for path in paths]
    except OSError as error:
        raise SystemExit(f"missing thunk ABI source {relative}: {error}")
    if hashes[0] != hashes[1]:
        raise SystemExit(f"host/GuestLibs ABI source differs at {relative}; rebuild fex_thunk_test-guest")
    print(f"ABI source match: {relative} sha256={hashes[0]}")

generated = os.path.join(build, "gen/thunkgen_guest_libfex_thunk_test.inl")
objects = glob.glob(os.path.join(build, "CMakeFiles/fex_thunk_test-guest.dir/**/Guest.cpp.o"), recursive=True)
if not os.path.isfile(generated) or len(objects) != 1:
    raise SystemExit("GuestLibs must contain one generated interface and exactly one Guest.cpp.o")
generated_mtime = os.stat(generated).st_mtime_ns
for relative in abi_inputs[1:3] + (abi_inputs[5],):
    if os.stat(os.path.join(guest_source, relative)).st_mtime_ns > generated_mtime:
        raise SystemExit(f"GuestLibs generated thunk interface is stale after {relative}; rebuild target")
object_mtime = os.stat(objects[0]).st_mtime_ns
for relative in (abi_inputs[0], abi_inputs[1], abi_inputs[3], abi_inputs[4]):
    if os.stat(os.path.join(guest_source, relative)).st_mtime_ns > object_mtime:
        raise SystemExit(f"GuestLibs Guest.cpp.o is stale after {relative}; rebuild target")
if generated_mtime > object_mtime:
    raise SystemExit("GuestLibs Guest.cpp.o predates its generated interface; rebuild target")
print(f"GuestLibs object: {objects[0]}")
print(f"GuestLibs generated interface: {generated}")
PY
then
  fail 'GuestLibs source/object ABI validation failed'
fi

guest_object_root="$guest_build_dir/CMakeFiles/fex_thunk_test-guest.dir"
mapfile -t guest_objects < <(find "$guest_object_root" -type f -name Guest.cpp.o -print)
((${#guest_objects[@]} == 1)) || fail "expected exactly one Guest.cpp.o, found ${#guest_objects[@]}"
guest_object="${guest_objects[0]}"
nm --defined-only "$guest_object" | grep -F ' fexthunks_fex_loadlib' >/dev/null || \
  fail 'Guest.cpp.o is missing the LOAD_LIB registration function'
readelf -S "$guest_object" | grep -F '.init_array' >/dev/null || \
  fail 'Guest.cpp.o is missing LOAD_LIB constructor registration'

fixture="$script_dir/../test/fixtures/elf-thunk-repacking.cpp"
[[ -s $fixture ]] || fail "repacking fixture is missing: $fixture"
package_rootfs="$package_dir/rootfs"
if [[ -e $package_dir ]]; then
  [[ -d $package_dir ]] || fail "package path is not a directory: $package_dir"
  [[ -z $(find "$package_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || fail "package directory must be empty: $package_dir"
else
  mkdir -p -- "$package_dir"
fi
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

host_thunk_guest_path="$host_library_dir/libfex_thunk_test-host.so"
module_guest_path=/usr/lib/libfex_thunk_test.so
install_rootfs_file "$host_thunk_guest_path" "$host_thunk" 0755
install_rootfs_file "$module_guest_path" "$implementation_module" 0644

consumer_dir="$package_dir/consumer"
mkdir -- "$consumer_dir"
compiler="${CXX:-g++}"
command -v "$compiler" >/dev/null 2>&1 || fail "native C++ compiler is missing: $compiler"
consumer="$consumer_dir/elf-thunk-repacking"
printf 'Building x86-64 repacking fixture with the existing Guest.cpp.o; GNU_RELRO is disabled for NOMMU.\n'
"$compiler" -std=gnu++20 -O2 -Wall -Wextra -Werror -fPIE -static-pie -Wl,-z,norelro \
  -DGUEST_THUNK_LIBRARY \
  -I"$guest_source/ThunkLibs/libfex_thunk_test" \
  -I"$guest_source/ThunkLibs/include" \
  "$fixture" "$guest_object" -o "$consumer"
program_headers="$(readelf -l "$consumer")"
grep -Fq 'Type:                              DYN (Position-Independent Executable file)' < <(readelf -h "$consumer") || \
  fail 'repacking consumer is not a position-independent ELF executable'
grep -Fq 'Machine:                           Advanced Micro Devices X86-64' < <(readelf -h "$consumer") || \
  fail 'repacking consumer is not x86-64'
if grep -Fq 'INTERP' <<<"$program_headers" || grep -Fq 'GNU_RELRO' <<<"$program_headers"; then
  fail 'repacking consumer has an unexpected interpreter or GNU_RELRO segment'
fi

expected_stdout="$package_dir/expected.stdout"
printf 'THUNK_REPACK_OK\n' >"$expected_stdout"
printf 'FEX build: %s\n' "$fex_build"
printf 'FEX_WASM_SOFTWARE_MAPPINGS: %s\n' "$software_mappings"
printf 'Host thunk artifact: %s\n' "$host_thunk"
sha256sum -- "$host_thunk"
printf 'Host implementation module staged at: %s\n' "$module_guest_path"
sha256sum -- "$implementation_module"
printf 'x86 guest consumer: %s\n' "$consumer"
sha256sum -- "$consumer"
printf 'This --norelro consumer does not provide GNU_RELRO protection.\n'

"$script_dir/run-linux-fex.sh" \
  --sdk-root "$sdk_root" \
  --runtime-assets "$runtime_assets" \
  --kernel-js "$kernel_js" \
  --fex-build "$fex_build" \
  --work-dir "$work_dir" \
  --timeout-seconds "$timeout_seconds" \
  --guest-elf "$consumer" \
  --guest-rootfs "$package_rootfs" \
  --expected-stdout "$expected_stdout" \
  --expected-exit 0
