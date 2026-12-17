#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
prototype_root="$(cd -- "$script_dir/.." && pwd)"
if [[ -n ${WAFEX64_SOURCE_DIR:-} ]]; then
  fex_source="$WAFEX64_SOURCE_DIR"
elif [[ -d "$script_dir/../External/FEX" ]]; then
  fex_source="$(cd -- "$script_dir/../External/FEX" && pwd)"
else
  fex_source="$(cd -- "$script_dir/../../FEX-wasm" && pwd)"
fi
build_dir="${WAFEX64_BUILD_DIR:-/tmp/wafex64-d76ef92-build}"
output_dir="${FEX_NONIDENTITY_MEMORY_BUILD_DIR:-/tmp/fex-nonidentity-memory-probe}"
command_wrapper="${WAFEX_COMMAND_WRAPPER:-/tmp/wafex-sdk-nix-bootstrap/run-command}"

usage() {
  cat <<'EOF'
Usage: build-nonidentity-memory-probe.sh [--build-dir PATH] [--output-dir PATH]

Build a standalone Linux/Wasm consumer from the current GuestMemory,
GuestAddressSpace, UserMemory, InstructionFetch, and GuestExecutionScope
sources. The build uses flags from an existing Wafex64 compile database but
never invokes or writes to that build tree. Run the resulting module with the
matching Linux/Wasm runtime, for example:

  scripts/run-linux-runtime.sh <runtime-assets-wasm64> \
    /tmp/fex-nonidentity-memory-probe/nonidentity-memory.wasm
EOF
}

while (($#)); do
  case "$1" in
  --build-dir | --output-dir)
    (($# >= 2)) || { usage >&2; exit 2; }
    case "$1" in
      --build-dir) build_dir="$2" ;;
      --output-dir) output_dir="$2" ;;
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

for required in "$build_dir/compile_commands.json" "$build_dir/CMakeCache.txt" "$fex_source/FEXCore/include/FEXCore/Core/CoreState.h" "$command_wrapper"; do
  [[ -e $required ]] || { printf 'required input is missing: %s\n' "$required" >&2; exit 2; }
done

output_dir="$(realpath -m -- "$output_dir")"
case "$output_dir/" in
  /tmp/*) [[ $output_dir != /tmp ]] || { echo 'output directory must be under /tmp' >&2; exit 2; } ;;
  *) printf 'output directory must be under /tmp: %s\n' "$output_dir" >&2; exit 2 ;;
esac
mkdir -p -- "$output_dir"

printf 'Prototype source: %s\n' "$prototype_root"
printf 'FEX headers: %s\n' "$fex_source"
printf 'Compile flags: %s\n' "$build_dir/compile_commands.json"
printf 'Output module: %s/nonidentity-memory.wasm\n' "$output_dir"

"$command_wrapper" python3 - "$build_dir" "$fex_source" "$prototype_root" "$output_dir" <<'PY'
import json
import pathlib
import shlex
import subprocess
import sys

build = pathlib.Path(sys.argv[1])
fex_source = pathlib.Path(sys.argv[2])
prototype = pathlib.Path(sys.argv[3])
output = pathlib.Path(sys.argv[4])
cache = (build / "CMakeCache.txt").read_text()
sdk_root = None
for line in cache.splitlines():
    if line.startswith("WAFEX64_SDK_ROOT:PATH="):
        sdk_root = line.split("=", 1)[1]
        break
if not sdk_root:
    raise SystemExit("CMakeCache.txt has no WAFEX64_SDK_ROOT:PATH")

database = json.loads((build / "compile_commands.json").read_text())
entry = next((item for item in database if item["file"].endswith("/Source/Interface/Core/Runtime/GuestMemory.cpp")), None)
if entry is None:
    raise SystemExit("compile database has no GuestMemory.cpp entry")
tokens = shlex.split(entry["command"])
try:
    output_index = tokens.index("-o")
except ValueError as error:
    raise SystemExit("GuestMemory compile command has no -o option") from error
flags = tokens[1:output_index]

old_fex = "/tmp/wafex-local-source/FEX-wasm"
old_prototype = "/tmp/wafex-local-source/wafex"
flags = [arg.replace(old_fex, str(fex_source)).replace(old_prototype, str(prototype)) for arg in flags]
# CMake marks AddressSpace as exception-enabled while the base probe source
# uses -fno-exceptions. The final option matches that source-specific setting.
flags.append("-Wno-mismatched-tags")
compiler = str(pathlib.Path(sdk_root) / "bin/wasm-linux-dlopen-c++")
sources = [
    prototype / "test/nonidentity-memory.cpp",
    prototype / "Source/Interface/Core/Runtime/GuestMemory.cpp",
    prototype / "Source/Interface/Core/Runtime/GuestAddressSpace.cpp",
    prototype / "Source/Tools/LinuxEmulation/GuestBacking.cpp",
    prototype / "Source/Tools/LinuxEmulation/SharedFileBacking.cpp",
    prototype / "Source/Tools/LinuxEmulation/UserMemory.cpp",
    prototype / "Source/Interface/Core/Helpers/InstructionFetch.cpp",
    prototype / "Source/Tools/LinuxEmulation/GuestExecutionScope.cpp",
]
for source in sources:
    if not source.is_file():
        raise SystemExit(f"source is missing: {source}")

module = output / "nonidentity-memory.wasm"
command = [compiler, *flags, "-fexceptions", *(str(source) for source in sources), "-o", str(module)]
log = output / "build.log"
print("Compiling current production sources:")
for source in sources:
    print(f"  {source}")
with log.open("wb") as output_log:
    result = subprocess.run(command, check=False, stdout=output_log, stderr=subprocess.STDOUT)
if result.returncode:
    print(f"SDK compiler failed with status {result.returncode}; diagnostics: {log}")
    try:
        lines = log.read_text(errors="replace").splitlines()
    except OSError:
        lines = []
    for line in lines[-80:]:
        print(line)
    raise SystemExit(result.returncode)
if not module.is_file() or module.stat().st_size == 0:
    raise SystemExit("SDK compiler succeeded without producing the consumer module")
print(f"Built module: {module} ({module.stat().st_size} bytes)")
PY
