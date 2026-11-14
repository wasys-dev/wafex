#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

if (($# != 2)); then
  echo 'usage: run-linux-runtime.sh <runtime-assets-wasm64-store-path> <private-runtime.wasm>' >&2
  exit 2
fi

runtime_assets="$(realpath -e -- "$1")"
runtime_wasm="$(realpath -e -- "$2")"
store_hash='[0-9abcdfghijklmnpqrsvwxyz]{32}'
if [[ ! $runtime_assets =~ ^/nix/store/${store_hash}-linux-wasm-runtime-assets-wasm64$ ]]; then
  printf 'runtime assets must be the public wasm64 runtime-assets output: %s\n' "$runtime_assets" >&2
  exit 2
fi
if [[ ! -s $runtime_wasm ]]; then
  printf 'private runtime wasm is missing or empty: %s\n' "$runtime_wasm" >&2
  exit 2
fi

for file in \
  "$runtime_assets/node" \
  "$runtime_assets/cpio" \
  "$runtime_assets/kernel/dist/index.js" \
  "$runtime_assets/runner/run-test.js"; do
  if [[ ! -e $file ]]; then
    printf 'runtime asset is missing: %s\n' "$file" >&2
    exit 1
  fi
done
if [[ ! -x "$runtime_assets/node" || ! -x "$runtime_assets/cpio" ]]; then
  echo 'runtime assets must provide executable node and cpio tools' >&2
  exit 1
fi
for tool in find realpath timeout; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'required host tool is missing: %s\n' "$tool" >&2
    exit 2
  fi
done

work_dir="$(mktemp -d /tmp/fex-wasm-runtime.XXXXXX)"
trap 'rm -rf -- "$work_dir"' EXIT
root="$work_dir/root"
mkdir -p "$root/proc"
chmod 0755 "$root" "$root/proc"
install -m 0755 -- "$runtime_wasm" "$root/init"

(
  cd "$root"
  find . -print0 | "$runtime_assets/cpio" --null --create --format=newc --owner=0:0
) >"$work_dir/initramfs.cpio"

timeout --kill-after=5 300 \
  "$runtime_assets/node" "$runtime_assets/runner/run-test.js" --cpus 1 \
  "$runtime_assets/kernel/dist/index.js" "$work_dir/initramfs.cpio"
