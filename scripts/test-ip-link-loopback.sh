#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

sdk_root=""
runtime_assets=""
kernel_js=""
fex_build=""
work_dir=""
ip_binary="/usr/bin/ip"

usage() {
  cat <<'EOF'
Usage: test-ip-link-loopback.sh --sdk-root PATH --runtime-assets PATH \
       --kernel-js PATH --fex-build PATH --work-dir PATH [--ip-binary PATH]

Stage a dynamic x86-64 iproute2 executable and its host-resolved shared-library
closure into a temporary guest rootfs, then verify `ip link show dev lo` through
the Linux/Wasm FEX launcher. The launcher configures the guest loopback device.
The expected output is pinned in test/fixtures/iproute2-link-lo.stdout.
EOF
}

fail() {
  printf 'test-ip-link-loopback: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --sdk-root | --runtime-assets | --kernel-js | --fex-build | --work-dir | --ip-binary)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
    --sdk-root) sdk_root="$value" ;;
    --runtime-assets) runtime_assets="$value" ;;
    --kernel-js) kernel_js="$value" ;;
    --fex-build) fex_build="$value" ;;
    --work-dir) work_dir="$value" ;;
    --ip-binary) ip_binary="$value" ;;
    esac
    ;;
  -h | --help)
    usage
    exit 0
    ;;
  *) fail "unknown argument: $1" ;;
  esac
done

for name in sdk_root runtime_assets kernel_js fex_build work_dir; do
  [[ -n ${!name} ]] || fail "required option is missing: --${name//_/-}"
done

for tool in realpath python3 readelf ldd sha256sum; do
  command -v "$tool" >/dev/null 2>&1 || fail "required host tool is missing: $tool"
done
ip_binary="$(realpath -e -- "$ip_binary")" || fail 'ip binary does not exist'
sdk_root="$(realpath -e -- "$sdk_root")"
runtime_assets="$(realpath -e -- "$runtime_assets")"
kernel_js="$(realpath -e -- "$kernel_js")"
fex_build="$(realpath -e -- "$fex_build")"
work_dir="$(realpath -m -- "$work_dir")"

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
run_script="$script_dir/run-linux-fex.sh"
expected_output="$script_dir/../test/fixtures/iproute2-link-lo.stdout"
[[ -s $run_script ]] || fail 'run-linux-fex.sh is missing'
[[ -s $expected_output ]] || fail 'pinned loopback output fixture is missing'

guest_rootfs="${work_dir}.guest-rootfs"
[[ $guest_rootfs == /tmp/* ]] || fail 'work directory must be under /tmp'
[[ ! -e $guest_rootfs ]] || fail "guest rootfs path already exists: $guest_rootfs"
mkdir -p -- "$guest_rootfs"
trap 'rm -rf -- "$guest_rootfs"' EXIT
python3 - "$ip_binary" "$guest_rootfs" <<'PY'
import os
import pathlib
import re
import shutil
import subprocess
import sys

binary = pathlib.Path(sys.argv[1]).resolve(strict=True)
root = pathlib.Path(sys.argv[2]).resolve(strict=True)

header = subprocess.run(['readelf', '-h', str(binary)], check=True, text=True, capture_output=True).stdout
if not re.search(r'Machine:\s+Advanced Micro Devices X86-64', header):
    raise SystemExit('ip binary is not x86-64')
program_headers = subprocess.run(['readelf', '-l', str(binary)], check=True, text=True, capture_output=True).stdout
match = re.search(r'Requesting program interpreter:\s*([^]]+)', program_headers)
if not match:
    raise SystemExit('ip binary is not dynamically linked')
interpreter = pathlib.Path(match.group(1))
if not interpreter.is_absolute() or not interpreter.is_file():
    raise SystemExit(f'ELF interpreter is unavailable: {interpreter}')

ldd = subprocess.run(['ldd', str(binary)], check=True, text=True, capture_output=True).stdout
dependencies = {}
for line in ldd.splitlines():
    match = re.match(r'\s*(\S+)\s+=>\s+(\S+)', line)
    if match:
        soname, source = match.groups()
        if source == 'not':
            raise SystemExit(f'unresolved dependency: {line.strip()}')
        if '/' in soname:
            raise SystemExit(f'unexpected dependency name: {soname}')
        source_path = pathlib.Path(source)
        if not source_path.is_file():
            raise SystemExit(f'dependency does not resolve to a file: {source}')
        dependencies[soname] = source_path.resolve(strict=True)
if not dependencies:
    raise SystemExit('ldd did not report a shared-library closure')

binary_destination = root / 'usr/bin/ip'
binary_destination.parent.mkdir(parents=True, exist_ok=True)
shutil.copy2(binary, binary_destination)

library_directory = root / 'lib/x86_64-linux-gnu'
library_directory.mkdir(parents=True, exist_ok=True)
for soname, source in dependencies.items():
    shutil.copy2(source, library_directory / soname)

interpreter_source = interpreter.resolve(strict=True)
interpreter_destination = root / interpreter.relative_to('/')
interpreter_destination.parent.mkdir(parents=True, exist_ok=True)
shutil.copy2(interpreter_source, interpreter_destination)

print(f'staged {binary.name}: sha256={__import__("hashlib").sha256(binary.read_bytes()).hexdigest()}')
print(f'staged {len(dependencies)} shared libraries and {interpreter}')
PY

"$run_script" \
  --sdk-root "$sdk_root" \
  --runtime-assets "$runtime_assets" \
  --kernel-js "$kernel_js" \
  --fex-build "$fex_build" \
  --work-dir "$work_dir" \
  --guest-elf "$ip_binary" \
  --guest-rootfs "$guest_rootfs" \
  --guest-arg link --guest-arg show --guest-arg dev --guest-arg lo \
  --expected-stdout "$expected_output" \
  --expected-exit 0
