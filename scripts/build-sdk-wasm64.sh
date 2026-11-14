#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
sdk_root="${FEX_WASM64_SDK_ROOT:-}"
forward_args=()

usage() {
  cat <<'EOF'
Usage: build-sdk-wasm64.sh [--sdk-root PATH] [--build-dir PATH]

Build the standalone prototype RuntimeChain with the public dynamic wasm64
SDK. Supply an already-installed SDK with --sdk-root or FEX_WASM64_SDK_ROOT.
When omitted, the script only requests the public SDK from Nix substituters;
local and remote builds are disabled. The profile maximum is read from the
SDK's wasm-linux-executable.rsp and passed to build-wasm64.sh.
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
  --build-dir)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    forward_args+=(--build-dir "$2")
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

if [[ -z $sdk_root ]]; then
  if ! command -v nix >/dev/null 2>&1; then
    printf 'No SDK path was supplied and nix is unavailable. Set FEX_WASM64_SDK_ROOT to an imported public dynamic SDK.\n' >&2
    exit 2
  fi

  distro_dir="${FEX_WASM_DISTRO_DIR:-$script_dir/../../linux-wasm-builder/sources/distro}"
  if [[ ! -f "$distro_dir/flake.nix" ]]; then
    printf 'Public SDK flake was not found at %s. Set FEX_WASM_DISTRO_DIR or FEX_WASM64_SDK_ROOT.\n' "$distro_dir" >&2
    exit 2
  fi
  distro_dir="$(cd -- "$distro_dir" && pwd)"
  if ! sdk_paths="$(cd -- "$distro_dir" && nix build --max-jobs 0 --option builders '' --no-link --print-out-paths --print-build-logs .#sdk-dynamic-loader-wasm64)"; then
    cat >&2 <<EOF
The public dynamic SDK was not available from the local Nix store or configured substituters.
No local SDK build was started. Export/import the public linux64-abi-dynamic-wasm64 SDK closure,
then set FEX_WASM64_SDK_ROOT to its linux-wasm-dynamic-sdk-wasm64 store path. For example:

  zstd -d -c sdk-linux64-abi-dynamic-wasm64-<commit>.nar.zst | nix-store --import
  FEX_WASM64_SDK_ROOT=/nix/store/<hash>-linux-wasm-dynamic-sdk-wasm64 $script_dir/build-sdk-wasm64.sh

The closure artifact is produced by the distro repository's workflow_dispatch SDK export mode.
EOF
    exit 2
  fi
  mapfile -t sdk_paths <<<"$sdk_paths"
  if ((${#sdk_paths[@]} != 1)); then
    printf 'expected exactly one SDK path from Nix, got %s\n' "${#sdk_paths[@]}" >&2
    exit 2
  fi
  sdk_root="${sdk_paths[0]}"
fi

sdk_materials="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials"
linker_response="$sdk_materials/startup-sysroot/lib/wasm-linux-executable.rsp"
if [[ ! -x "$sdk_root/bin/wasm-linux-dlopen-cc" || ! -x "$sdk_root/bin/wasm-linux-dlopen-c++" ]]; then
  printf 'SDK root must contain public dynamic compiler drivers: %s\n' "$sdk_root" >&2
  exit 2
fi
if [[ ! -f $linker_response ]]; then
  printf 'SDK executable linker response file is missing: %s\n' "$linker_response" >&2
  printf 'Use an imported public dynamic SDK and set FEX_WASM64_SDK_ROOT to its store path.\n' >&2
  exit 2
fi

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
if ((10#$memory_bytes == 0 || 10#$memory_bytes % 65536 != 0)); then
  printf 'SDK --max-memory must be a positive whole number of 64-KiB pages: %s\n' "$memory_bytes" >&2
  exit 2
fi
maximum_memory_pages=$((10#$memory_bytes / 65536))

exec "$script_dir/build-wasm64.sh" \
  --sdk-root "$sdk_root" \
  --max-memory-pages "$maximum_memory_pages" \
  "${forward_args[@]}"
