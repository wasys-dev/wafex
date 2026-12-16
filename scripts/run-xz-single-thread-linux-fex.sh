#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "$script_dir/../.." && pwd)"
run_linux_fex="$script_dir/run-linux-fex.sh"
work_dir="${WORK_DIR:-/tmp/luna-xz-single-thread-20261113}"
sdk_root="${SDK_ROOT:-/nix/store/vbx25l1g1zgdwfbxi007q20qf4pwbr19-linux-wasm-dynamic-sdk-wasm64}"
runtime_assets="${RUNTIME_ASSETS:-/nix/store/a8c526a6fbpw9kacp3cj4s6dgp06r9hc-linux-wasm-runtime-assets-wasm64}"
kernel_js="${KERNEL_JS:-/tmp/linux-wasm-c5debac-worker-publication-runtime-20261113/dist/index.js}"
fex_build="${FEX_BUILD:-/tmp/fex-main-mawk-division-20261113/fex-build}"
command_wrapper="${WAFEX_COMMAND_WRAPPER:-/tmp/wafex-sdk-nix-bootstrap/run-command}"

if [[ -e $work_dir ]]; then
  printf 'xz fixture work directory already exists; preserve it and choose a fresh WORK_DIR: %s\n' "$work_dir" >&2
  exit 2
fi
mkdir -m 0700 -- "$work_dir"

rootfs="$work_dir/rootfs"
mkdir -p -- "$rootfs/usr/bin" "$rootfs/lib64" "$rootfs/lib/x86_64-linux-gnu"
mkdir -p -- "$work_dir/compress" "$work_dir/decompress"

guest_xz=/usr/bin/xz
guest_interp=/lib64/ld-linux-x86-64.so.2
guest_libc=/lib/x86_64-linux-gnu/libc.so.6
guest_liblzma=/lib/x86_64-linux-gnu/liblzma.so.5
source_interp="$(realpath -e -- "$guest_interp")"
source_libc="$(realpath -e -- "$guest_libc")"
source_liblzma="$(realpath -e -- "$guest_liblzma")"

readelf -h "$guest_xz" >"$work_dir/xz-elf-header.txt"
readelf -l "$guest_xz" >"$work_dir/xz-program-headers.txt"
readelf -d "$guest_xz" >"$work_dir/xz-dynamic-section.txt"
ldd "$guest_xz" >"$work_dir/xz-ldd.txt"
grep -Fq "Requesting program interpreter: $guest_interp" "$work_dir/xz-program-headers.txt"
grep -Fq 'liblzma.so.5 => /lib/x86_64-linux-gnu/liblzma.so.5' "$work_dir/xz-ldd.txt"
grep -Fq 'libc.so.6 => /lib/x86_64-linux-gnu/libc.so.6' "$work_dir/xz-ldd.txt"
if grep -Fq 'not found' "$work_dir/xz-ldd.txt"; then
  printf 'xz has an unresolved host dependency:\n' >&2
  cat "$work_dir/xz-ldd.txt" >&2
  exit 1
fi

install -m 0755 -- "$guest_xz" "$rootfs/usr/bin/xz"
install -m 0755 -- "$source_interp" "$rootfs/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"
ln -s -- ../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$rootfs/lib64/ld-linux-x86-64.so.2"
install -m 0644 -- "$source_libc" "$rootfs/lib/x86_64-linux-gnu/libc.so.6"
install -m 0644 -- "$source_liblzma" "$rootfs/lib/x86_64-linux-gnu/${source_liblzma##*/}"
ln -s -- "${source_liblzma##*/}" "$rootfs/lib/x86_64-linux-gnu/liblzma.so.5"

python3 - "$work_dir/input.bin" <<'PY'
import pathlib
import sys

state = 0x6D2B79F5
data = bytearray()
for _ in range(16 * 1024):
    state ^= (state << 13) & 0xFFFFFFFF
    state ^= state >> 17
    state ^= (state << 5) & 0xFFFFFFFF
    data.append(state & 0xFF)
pathlib.Path(sys.argv[1]).write_bytes(data)
PY

/usr/bin/xz --threads=1 --compress --stdout -- "$work_dir/input.bin" >"$work_dir/native-compressed.xz"
/usr/bin/xz --threads=1 --decompress --stdout -- "$work_dir/native-compressed.xz" >"$work_dir/native-roundtrip.bin"
cmp -- "$work_dir/input.bin" "$work_dir/native-roundtrip.bin"
cp -- "$work_dir/input.bin" "$rootfs/input.bin"
cp -- "$work_dir/native-compressed.xz" "$rootfs/input.xz"

run_xz() {
  local stage="$1"
  local expected_stdout="$2"
  shift 2

  "$command_wrapper" "$run_linux_fex" \
    --sdk-root "$sdk_root" \
    --runtime-assets "$runtime_assets" \
    --kernel-js "$kernel_js" \
    --fex-build "$fex_build" \
    --work-dir "$work_dir/$stage" \
    --timeout-seconds 180 \
    --guest-elf "$guest_xz" \
    --guest-rootfs "$rootfs" \
    --guest-arg --threads=1 \
    "$@" \
    --expected-stdout "$expected_stdout" \
    --expected-exit 0 \
    2>&1 | tee "$work_dir/$stage.log"
}

run_xz compress "$work_dir/native-compressed.xz" \
  --guest-arg --compress \
  --guest-arg --stdout \
  --guest-arg /input.bin

run_xz decompress "$work_dir/input.bin" \
  --guest-arg --decompress \
  --guest-arg --stdout \
  --guest-arg /input.xz

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"

sha256sum \
  "$guest_xz" \
  "$source_interp" \
  "$source_libc" \
  "$source_liblzma" \
  "$kernel_js" \
  "$fex_binary" \
  "$fex_server" \
  "$work_dir/input.bin" \
  "$work_dir/native-compressed.xz" \
  "$work_dir/native-roundtrip.bin" \
  "$work_dir/compress/initramfs.cpio" \
  "$work_dir/decompress/initramfs.cpio" >"$work_dir/SHA256SUMS"

printf 'XZ_SINGLE_THREAD_NATIVE_AND_FEX_ORACLE_OK\n'
printf 'work_dir=%s\n' "$work_dir"
printf 'input_bytes=%s\n' "$(stat -c %s -- "$work_dir/input.bin")"
printf 'compressed_bytes=%s\n' "$(stat -c %s -- "$work_dir/native-compressed.xz")"
