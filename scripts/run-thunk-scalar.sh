#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
fex_build=""
guest_build_dir=""
sdk_root=""
runtime_assets=""
kernel_js=""
run_work_dir=""
package_dir="${FEX_THUNK_SCALAR_PACKAGE_DIR:-/tmp/fex-thunk-scalar-package}"
base_guest_rootfs=""
timeout_seconds=300

usage() {
  cat <<'EOF'
Usage: run-thunk-scalar.sh --fex-build PATH --guest-build-dir PATH \
                            --sdk-root PATH --runtime-assets PATH \
                            --kernel-js PATH --work-dir EMPTY \
                            [--package-dir EMPTY] [--guest-rootfs BASE] \
                            [--timeout-seconds COUNT]

Build the private static-PIE scalar thunk consumer from an existing normal
GuestLibs build, stage the actual HostLibs Wasm thunk at FEX's configured
host-thunk path and the implementation module at the Wasm host loader's
/usr/lib path, then run it through scripts/run-linux-fex.sh. The host build and
GuestLibs build are read-only inputs. The consumer uses --norelro for the
current NOMMU reference path; it does not provide GNU_RELRO page protection.
The runtime launch must be started inside the private SDK command environment.

--fex-build is the normal wasm64 FEX build directory containing Bin/FEX,
Bin/FEXServer, CMakeCache.txt, and the linked HostLibs outputs. --guest-build-dir
is the normal native x86-64 GuestLibs build with the generated Guest.cpp.o.
--guest-rootfs optionally supplies a base guest tree; the source tree is copied
into a private package root before adding the two Wasm artifacts.
EOF
}

fail() {
  printf 'run-thunk-scalar: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --fex-build | --guest-build-dir | --sdk-root | --runtime-assets | \
  --kernel-js | --work-dir | --package-dir | --guest-rootfs | --timeout-seconds)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
    --fex-build) fex_build="$value" ;;
    --guest-build-dir) guest_build_dir="$value" ;;
    --sdk-root) sdk_root="$value" ;;
    --runtime-assets) runtime_assets="$value" ;;
    --kernel-js) kernel_js="$value" ;;
    --work-dir) run_work_dir="$value" ;;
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

for name in fex_build guest_build_dir sdk_root runtime_assets kernel_js run_work_dir; do
  if [[ -z ${!name} ]]; then
    printf 'required option is missing: --%s\n' "${name//_/-}" >&2
    usage >&2
    exit 2
  fi
done

[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail '--timeout-seconds must be a positive base-10 integer'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail '--timeout-seconds must be greater than zero'

for tool in realpath file od tr sha256sum sed head grep python3 cp chmod mkdir find awk; do
  command -v "$tool" >/dev/null 2>&1 || fail "required host tool is missing: $tool"
done

fex_build="$(realpath -e -- "$fex_build")" || fail 'FEX build directory does not exist'
guest_build_dir="$(realpath -e -- "$guest_build_dir")" || fail 'GuestLibs build directory does not exist'
sdk_root="$(realpath -e -- "$sdk_root")" || fail 'SDK root does not exist'
runtime_assets="$(realpath -e -- "$runtime_assets")" || fail 'runtime assets directory does not exist'
kernel_js="$(realpath -e -- "$kernel_js")" || fail 'kernel JavaScript module does not exist'
run_work_dir="$(realpath -m -- "$run_work_dir")"
package_dir="$(realpath -m -- "$package_dir")"
if [[ -n $base_guest_rootfs ]]; then
  base_guest_rootfs="$(realpath -e -- "$base_guest_rootfs")" || fail 'base guest rootfs does not exist'
  [[ -d $base_guest_rootfs ]] || fail '--guest-rootfs must name a directory'
  [[ $base_guest_rootfs != / ]] || fail '--guest-rootfs must be a staging tree, not host root /'
fi

for output_dir in "$run_work_dir" "$package_dir"; do
  case "$output_dir/" in
  /tmp/*) [[ $output_dir != /tmp ]] || fail 'output directories must be children of /tmp' ;;
  *) fail "output directories must be under /tmp: $output_dir" ;;
  esac
done
case "$run_work_dir/" in
"$package_dir/"*) fail '--work-dir and --package-dir must be separate, non-nested directories' ;;
esac
case "$package_dir/" in
"$run_work_dir/"*) fail '--package-dir and --work-dir must be separate, non-nested directories' ;;
esac

cache_file="$fex_build/CMakeCache.txt"
[[ -s $cache_file ]] || fail "FEX build cache is missing: $cache_file"
cache_value() {
  awk -v key="$1" 'index($0, key ":") == 1 { sub(/^[^=]*=/, ""); print; exit }' "$cache_file"
}

install_prefix="$(cache_value CMAKE_INSTALL_PREFIX)"
fex_source="$(cache_value FEX_SOURCE_DIR)"
cache_sdk_root="$(cache_value FEX_WASM64_SDK_ROOT)"
software_mappings="$(cache_value FEX_WASM_SOFTWARE_MAPPINGS)"
[[ $install_prefix == /* ]] || fail 'FEX build cache has no absolute CMAKE_INSTALL_PREFIX'
[[ -n $fex_source && -d $fex_source ]] || fail 'FEX source path in CMakeCache.txt is missing'
[[ -n $cache_sdk_root && -d $cache_sdk_root ]] || fail 'FEX build cache has no usable FEX_WASM64_SDK_ROOT'
fex_source="$(realpath -e -- "$fex_source")"
cache_sdk_root="$(realpath -e -- "$cache_sdk_root")"
[[ $sdk_root == "$cache_sdk_root" ]] || \
  fail "requested SDK root does not match the FEX build cache (requested $sdk_root, cached $cache_sdk_root)"
case "$software_mappings" in
ON | OFF) ;;
*) fail "FEX_WASM_SOFTWARE_MAPPINGS is not recorded as ON/OFF in the FEX build cache: ${software_mappings:-<missing>}" ;;
esac

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"
host_thunk="$fex_build/HostLibs_64/libfex_thunk_test-host.so"
implementation_module="$fex_build/ThunkLibs/HostLibs/libfex_thunk_test.so"
for artifact in "$fex_binary" "$host_thunk" "$implementation_module"; do
  [[ -s $artifact ]] || fail "required real FEX thunk artifact is missing: $artifact"
done
[[ -s $fex_server ]] || fail "FEXServer is missing; build the FEXServer target first: $fex_server"

assert_wasm_module() {
  local artifact="$1"
  local magic
  magic="$(od -An -t x1 -N4 "$artifact" | tr -d ' \n')"
  [[ $magic == 0061736d ]] || fail "expected a Wasm module artifact: $artifact"
}
assert_wasm_module "$host_thunk"
assert_wasm_module "$implementation_module"

generated_config="$fex_build/generated/Config/Config.json"
host_install_script="$fex_build/ThunkLibs/HostLibs/cmake_install.cmake"
module_install_script="$fex_build/ThunkLibs/HostLibs/cmake_install.cmake"
rootfs_paths_helper="$script_dir/rootfs_paths.py"
for input in "$generated_config" "$host_install_script" "$module_install_script" "$rootfs_paths_helper"; do
  [[ -s $input ]] || fail "required FEX packaging metadata is missing: $input"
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
    raise SystemExit("generated FEX config must contain one absolute ThunkHostLibs default")
print(found[0].rstrip("/"))
PY
)" || fail 'cannot read the generated ThunkHostLibs default'

host_install_path="$(python3 - "$host_install_script" "$host_thunk" <<'PY'
import os
import re
import sys

install_script, artifact = sys.argv[1:]
pattern = re.compile(r'file\(INSTALL DESTINATION "([^"]+)" TYPE SHARED_LIBRARY FILES "([^"]+)"\)')
destinations = []
for line in open(install_script, encoding="utf-8"):
    if "file(INSTALL DESTINATION" not in line:
        continue
    match = pattern.search(line)
    if match and os.path.normpath(match.group(2)) == os.path.normpath(artifact):
        destinations.append(os.path.normpath(os.path.join(match.group(1), os.path.basename(artifact))))
if len(destinations) != 1 or not destinations[0].startswith("/"):
    raise SystemExit("HostLibs install rules must identify exactly one absolute 64-bit thunk destination")
print(destinations[0])
PY
)" || fail 'cannot read the HostLibs install destination'
expected_host_install_path="$host_library_dir/libfex_thunk_test-host.so"
[[ $host_install_path == "$expected_host_install_path" ]] || \
  fail "generated ThunkHostLibs path and HostLibs install rule disagree ($host_library_dir vs $host_install_path)"

module_install_path="$(python3 - "$module_install_script" "$implementation_module" "$install_prefix" <<'PY'
import os
import re
import sys

install_script, artifact, prefix = sys.argv[1:]
pattern = re.compile(r'file\(INSTALL DESTINATION "([^"]+)" TYPE SHARED_LIBRARY FILES "([^"]+)"\)')
destinations = []
for line in open(install_script, encoding="utf-8"):
    if "file(INSTALL DESTINATION" not in line:
        continue
    match = pattern.search(line)
    if match and os.path.normpath(match.group(2)) == os.path.normpath(artifact):
        destination = match.group(1).replace("${CMAKE_INSTALL_PREFIX}", prefix)
        if "$" in destination:
            raise SystemExit("module install destination contains an unresolved CMake variable")
        destinations.append(os.path.normpath(os.path.join(destination, os.path.basename(artifact))))
if len(destinations) != 1 or not destinations[0].startswith("/"):
    raise SystemExit("normal install rules must identify exactly one absolute implementation-module path")
print(destinations[0])
PY
)" || fail 'cannot read the implementation-module install destination'
install_libdir="$(cache_value CMAKE_INSTALL_LIBDIR)"
[[ -n $install_libdir && $install_libdir != /* ]] || fail 'FEX build cache has no relative CMAKE_INSTALL_LIBDIR'
expected_module_install_path="$(python3 - "$install_prefix" "$install_libdir" <<'PY'
import os
import sys

print(os.path.normpath(os.path.join(sys.argv[1], sys.argv[2], "libfex_thunk_test.so")))
PY
)"
[[ $module_install_path == "$expected_module_install_path" ]] || \
  fail "implementation module install rule and FEX install cache disagree ($module_install_path vs $expected_module_install_path)"

guest_cache="$guest_build_dir/CMakeCache.txt"
[[ -s $guest_cache ]] || fail "normal GuestLibs CMakeCache is missing: $guest_cache"
guest_source="$(awk 'index($0, "FEX_PROJECT_SOURCE_DIR:") == 1 { sub(/^[^=]*=/, ""); print; exit }' "$guest_cache")"
[[ -n $guest_source && -d $guest_source ]] || fail 'GuestLibs cache is missing FEX_PROJECT_SOURCE_DIR'
guest_source="$(realpath -e -- "$guest_source")"
if ! python3 - "$fex_source" "$guest_source" "$guest_build_dir" <<'PY'
import hashlib
import glob
import os
import sys

host_source, guest_source, guest_build = sys.argv[1:]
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
    hashes = []
    for path in paths:
        try:
            with open(path, "rb") as source_file:
                hashes.append(hashlib.sha256(source_file.read()).hexdigest())
        except OSError as error:
            raise SystemExit(f"required thunk ABI source is missing or unreadable: {path}: {error}")
    if hashes[0] != hashes[1]:
        raise SystemExit(
            f"host and GuestLibs thunk ABI source differs at {relative}; "
            "rebuild the normal fex_thunk_test-guest target against the host build's FEX source"
        )
    print(f"Thunk ABI source match: {relative} sha256={hashes[0]}")

generated = os.path.join(guest_build, "gen/thunkgen_guest_libfex_thunk_test.inl")
objects = glob.glob(os.path.join(
    guest_build,
    "CMakeFiles/fex_thunk_test-guest.dir/**/Guest.cpp.o",
), recursive=True)
if not os.path.isfile(generated) or len(objects) != 1:
    raise SystemExit(
        "normal GuestLibs target must contain its generated interface and exactly one Guest.cpp.o; "
        "rebuild fex_thunk_test-guest with the normal GuestLibs builder"
    )

generated_dependencies = (
    "ThunkLibs/libfex_thunk_test/api.h",
    "ThunkLibs/libfex_thunk_test/libfex_thunk_test_interface.cpp",
    "ThunkLibs/include/common/GeneratorInterface.h",
)
guest_object_dependencies = (
    "ThunkLibs/libfex_thunk_test/Guest.cpp",
    "ThunkLibs/libfex_thunk_test/api.h",
    "ThunkLibs/include/common/Guest.h",
    "ThunkLibs/include/common/PackedArguments.h",
)
generated_mtime = os.stat(generated).st_mtime_ns
for relative in generated_dependencies:
    if os.stat(os.path.join(guest_source, relative)).st_mtime_ns > generated_mtime:
        raise SystemExit(
            f"GuestLibs generated interface is stale after {relative}; "
            "rebuild fex_thunk_test-guest with the normal GuestLibs builder"
        )

object_path = objects[0]
object_mtime = os.stat(object_path).st_mtime_ns
object_dependencies = (*guest_object_dependencies,)
for relative in object_dependencies:
    if os.stat(os.path.join(guest_source, relative)).st_mtime_ns > object_mtime:
        raise SystemExit(
            f"GuestLibs Guest.cpp.o is stale after {relative}; "
            "rebuild fex_thunk_test-guest with the normal GuestLibs builder"
        )
if generated_mtime > object_mtime:
    raise SystemExit(
        "GuestLibs Guest.cpp.o predates its generated interface; "
        "rebuild fex_thunk_test-guest with the normal GuestLibs builder"
    )
print(f"GuestLibs ABI object: {object_path}")
print(f"GuestLibs generated interface: {generated}")
PY
then
  fail 'host and GuestLibs source contents are not ABI-compatible'
fi

package_rootfs="$package_dir/rootfs"
if [[ -e $package_dir ]]; then
  [[ -d $package_dir ]] || fail "package path is not a directory: $package_dir"
  [[ -z $(find "$package_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || \
    fail "package directory must be empty: $package_dir"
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
    --guest-path "$guest_parent" --mode 0755 >/dev/null || \
    fail "cannot create guest rootfs parent directory for $guest_path"
  python3 "$rootfs_paths_helper" install --root "$package_rootfs" \
    --guest-path "$guest_path" --source "$source_path" --mode "$mode" >/dev/null || \
    fail "cannot stage guest file at $guest_path"
}

host_thunk_guest_path="$host_library_dir/libfex_thunk_test-host.so"
module_guest_path=/usr/lib/libfex_thunk_test.so
install_rootfs_file "$host_thunk_guest_path" "$host_thunk" 0755
install_rootfs_file "$module_guest_path" "$implementation_module" 0644

consumer_dir="$package_dir/consumer"
mkdir -- "$consumer_dir"
printf 'Building scalar consumer with the normal GuestLibs object; GNU_RELRO is disabled for the NOMMU reference run.\n'
"$script_dir/build-thunk-scalar-consumer.sh" \
  --fex-source "$fex_source" \
  --guest-build-dir "$guest_build_dir" \
  --output-dir "$consumer_dir" \
  --norelro
consumer="$consumer_dir/elf-thunk-scalar"
[[ -s $consumer ]] || fail "scalar consumer was not produced: $consumer"

expected_stdout="$package_dir/expected.stdout"
printf 'guest thunk returned 42\n' >"$expected_stdout"

printf 'FEX build: %s\n' "$fex_build"
printf 'Software mappings in FEX build cache: %s\n' "$software_mappings"
printf 'Host thunk: %s\n' "$host_thunk"
sha256sum -- "$host_thunk"
printf 'Wasm implementation: %s\n' "$implementation_module"
sha256sum -- "$implementation_module"
printf 'Staged host thunk: %s\n' "$host_thunk_guest_path"
printf 'Staged host-side implementation module: %s\n' "$module_guest_path"
printf 'Normal CMake install path (metadata): %s\n' "$module_install_path"
printf 'Scalar consumer: %s\n' "$consumer"
sha256sum -- "$consumer"
printf 'Private package rootfs: %s\n' "$package_rootfs"
printf 'Run work directory: %s\n' "$run_work_dir"
printf 'This --norelro static-PIE is a restricted NOMMU reference consumer; GNU_RELRO protection is not provided.\n'

"$script_dir/run-linux-fex.sh" \
  --sdk-root "$sdk_root" \
  --runtime-assets "$runtime_assets" \
  --kernel-js "$kernel_js" \
  --fex-build "$fex_build" \
  --work-dir "$run_work_dir" \
  --timeout-seconds "$timeout_seconds" \
  --guest-elf "$consumer" \
  --guest-rootfs "$package_rootfs" \
  --expected-stdout "$expected_stdout" \
  --expected-exit 0
