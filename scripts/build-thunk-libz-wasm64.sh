#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
prototype_root="$(cd -- "$script_dir/.." && pwd)"
libz_source="$prototype_root/ThunkLibs/libz"
if [[ -n ${FEX_WASM64_SOURCE_DIR:-} ]]; then
  fex_source="$FEX_WASM64_SOURCE_DIR"
elif [[ -d "$prototype_root/External/FEX" ]]; then
  fex_source="$prototype_root/External/FEX"
else
  fex_source="$prototype_root/../FEX-wasm"
fi
sdk_root="${FEX_WASM64_SDK_ROOT:-}"
sdk_toolchain=""
host_thunkgen="${FEX_HOST_THUNKGEN:-}"
host_args_file="${FEX_THUNKGEN_HOST_ARGS_FILE:-}"
generated_config_include="${FEX_GENERATED_CONFIG_INCLUDE:-}"
provider="${FEX_WASM_HOST_THUNK_PROVIDER:-}"
import_stub_tool=""
x86_dev_rootfs="${X86_DEV_ROOTFS:-/}"
zlib_archive="${FEX_ZLIB_1_3_1_ARCHIVE:-}"
build_dir="${FEX_WASM64_LIBZ_THUNK_BUILD_DIR:-/tmp/fex-thunk-libz-wasm64-build}"
deployment_dir=""
side="all"
jobs=2

readonly zlib_asset_url="https://api.github.com/repos/madler/zlib/releases/assets/147136750"
readonly zlib_archive_sha256="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

usage() {
  cat <<'EOF'
Usage: build-thunk-libz-wasm64.sh --sdk-root PATH --host-thunkgen PATH \
       --fex-source PATH --generated-config-include PATH \
       --host-clang-args-file PATH --provider PATH \
       [--zlib-archive PATH] [--sdk-toolchain PATH] [--import-stub-tool PATH] \
       [--guest-rootfs PATH] [--build-dir PATH] [--deployment-dir PATH] \
       [--side all|host|guest] [--jobs N]

Build a private wasm64 host thunk and x86-64 guest thunk for one-shot zlib,
checksums, streaming inflate/deflate, and FD-backed gzip
streams. The host links a
static copy of the pinned upstream zlib 1.3.1 source. Host and guest builds use
separate CMake trees and toolchains. Guest builds also produce a small
multi-block streaming compression/inflate consumer and a combined gzip runtime
consumer. With --deployment-dir, the all-side build stages both DSOs and that
consumer in a manifest-backed bundle for a normal FEX HostThunks dir/rootfs.
When no archive is supplied, the script fetches the official v1.3.1 release
asset over TLS and verifies its SHA-256 before extraction.
EOF
}

while (($#)); do
  case "$1" in
  --sdk-root | --host-thunkgen | --fex-source | --generated-config-include | \
  --host-clang-args-file | --provider | --zlib-archive | --sdk-toolchain | \
  --import-stub-tool | --guest-rootfs | --build-dir | --deployment-dir | --side | --jobs)
    (($# >= 2)) || { usage >&2; exit 2; }
    case "$1" in
      --sdk-root) sdk_root="$2" ;;
      --host-thunkgen) host_thunkgen="$2" ;;
      --fex-source) fex_source="$2" ;;
      --generated-config-include) generated_config_include="$2" ;;
      --host-clang-args-file) host_args_file="$2" ;;
      --provider) provider="$2" ;;
      --zlib-archive) zlib_archive="$2" ;;
      --sdk-toolchain) sdk_toolchain="$2" ;;
      --import-stub-tool) import_stub_tool="$2" ;;
      --guest-rootfs) x86_dev_rootfs="$2" ;;
      --build-dir) build_dir="$2" ;;
      --deployment-dir) deployment_dir="$2" ;;
      --side) side="$2" ;;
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

case "$side" in all | host | guest) ;; *) printf 'invalid --side: %s\n' "$side" >&2; exit 2 ;; esac
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { printf 'invalid --jobs: %s\n' "$jobs" >&2; exit 2; }

for command_name in cmake ninja realpath file uname sha256sum python3 grep readelf nm tar awk sed; do
  command -v "$command_name" >/dev/null || { printf 'required command is missing: %s\n' "$command_name" >&2; exit 2; }
done

fex_source="$(realpath -e -- "$fex_source")"
libz_source="$(realpath -e -- "$libz_source")"
build_dir="$(realpath -m -- "$build_dir")"
case "$build_dir/" in
  /tmp/*) [[ $build_dir != /tmp ]] || { printf 'build directory must be below /tmp\n' >&2; exit 2; } ;;
  *) printf 'build directory must be below /tmp: %s\n' "$build_dir" >&2; exit 2 ;;
esac
if [[ -n "$deployment_dir" ]]; then
  [[ $side == all ]] || { printf '%s\n' '--deployment-dir requires --side all' >&2; exit 2; }
  deployment_dir="$(realpath -m -- "$deployment_dir")"
  case "$deployment_dir/" in
    /tmp/*) [[ $deployment_dir != /tmp ]] || { printf 'deployment directory must be below /tmp\n' >&2; exit 2; } ;;
    *) printf 'deployment directory must be below /tmp: %s\n' "$deployment_dir" >&2; exit 2 ;;
  esac
  [[ ! -e $deployment_dir ]] || { printf 'deployment directory already exists: %s\n' "$deployment_dir" >&2; exit 2; }
fi

for input in libz_interface.cpp libz_Host.cpp libz_Guest.cpp InflateStream.h InflateStream.cpp DeflateStream.cpp DeflateParamsGuestTest.cpp DeflateBoundGuestTest.cpp DeflatePendingGuestTest.cpp CopyStream.cpp GzipStream.h GzipStream.cpp StreamRegistry.h InflateStreamGuestTest.cpp InflateStreamDictionaryGuestTest.cpp StreamCopyGuestTest.cpp GzipStreamGuestTest.cpp GzipCharGuestTest.cpp GzipSeekGuestTest.cpp GzipControlGuestTest.cpp GzipErrorGuestTest.cpp GzipErrnoGuestTest.cpp GzipFlushGuestTest.cpp GzipPutsGuestTest.cpp GzipUngetGuestTest.cpp GzipPrintfGuestTest.cpp GzipConfigGuestTest.cpp GzipGetsGuestTest.cpp GzipCloseModeGuestTest.cpp GzipRuntimeGuestTest.cpp SymbolVersionBaseGuestTest.cpp SymbolVersionIntermediate.cpp libz_guest.map CMakeLists.txt; do
  [[ -f "$libz_source/$input" ]] || { printf 'libz thunk source is missing: %s\n' "$libz_source/$input" >&2; exit 2; }
done
if [[ ! -f "$fex_source/ThunkLibs/include/common/Host.h" || ! -f "$fex_source/ThunkLibs/include/common/Guest.h" ]]; then
  printf 'FEX ThunkLibs headers are missing under %s\n' "$fex_source" >&2
  exit 2
fi
if [[ ! -d "$x86_dev_rootfs" || ( "$x86_dev_rootfs" != / && ! -d "$x86_dev_rootfs/usr/include" && ! -d "$x86_dev_rootfs/include" ) ]]; then
  printf 'guest x86 rootfs must be / or contain include headers: %s\n' "$x86_dev_rootfs" >&2
  exit 2
fi
x86_dev_rootfs="$(realpath -e -- "$x86_dev_rootfs")"

if [[ -z "$zlib_archive" ]]; then
  zlib_archive="$build_dir/sources/zlib-1.3.1.tar.gz"
  mkdir -p -- "$(dirname -- "$zlib_archive")"
  if [[ ! -f "$zlib_archive" ]]; then
    command -v curl >/dev/null || { printf 'curl is required to fetch the pinned zlib source\n' >&2; exit 2; }
    tmp_zlib_archive="$(mktemp -- "$(dirname -- "$zlib_archive")/.zlib-1.3.1.tar.gz.XXXXXX")"
    if ! curl --fail --silent --show-error --location \
      -H 'Accept: application/octet-stream' "$zlib_asset_url" -o "$tmp_zlib_archive"; then
      rm -f -- "$tmp_zlib_archive"
      exit 1
    fi
    tmp_archive_hash="$(sha256sum "$tmp_zlib_archive" | awk '{print $1}')"
    if [[ $tmp_archive_hash != "$zlib_archive_sha256" ]]; then
      rm -f -- "$tmp_zlib_archive"
      printf 'zlib 1.3.1 release archive hash mismatch: %s\n' "$tmp_archive_hash" >&2
      exit 2
    fi
    mv -f -- "$tmp_zlib_archive" "$zlib_archive"
  fi
fi
zlib_archive="$(realpath -e -- "$zlib_archive")"
archive_hash="$(sha256sum "$zlib_archive" | awk '{print $1}')"
if [[ $archive_hash != "$zlib_archive_sha256" ]]; then
  printf 'zlib 1.3.1 release archive hash mismatch: %s\n' "$zlib_archive" >&2
  exit 2
fi

source_root="$build_dir/source/zlib-1.3.1"
mkdir -p -- "$build_dir/source"
rm -rf -- "$source_root"
tar -xzf "$zlib_archive" -C "$build_dir/source"
[[ -f "$source_root/zlib.h" ]] || { printf 'release archive has an unexpected source layout\n' >&2; exit 2; }
grep -Fqx '#define ZLIB_VERSION "1.3.1"' "$source_root/zlib.h" || {
  printf 'release archive does not contain the pinned zlib 1.3.1 source\n' >&2
  exit 2
}
printf 'Pinned zlib 1.3.1 source archive: %s\n' "$archive_hash"

if [[ $side == host || $side == all ]]; then
  for required in sdk_root host_thunkgen generated_config_include host_args_file provider; do
    if [[ -z ${!required} ]]; then
      printf 'host build requires --%s\n' "${required//_/-}" >&2
      usage >&2
      exit 2
    fi
  done

  sdk_root="$(realpath -e -- "$sdk_root")"
  host_thunkgen="$(realpath -e -- "$host_thunkgen")"
  generated_config_include="$(realpath -e -- "$generated_config_include")"
  host_args_file="$(realpath -e -- "$host_args_file")"
  provider="$(realpath -e -- "$provider")"
  sdk_toolchain="${sdk_toolchain:-$fex_source/Data/CMake/toolchain_wasm64.cmake}"
  sdk_toolchain="$(realpath -e -- "$sdk_toolchain")"
  import_stub_tool="${import_stub_tool:-$sdk_root/bin/wasm-linux-write-import-stub}"
  import_stub_tool="$(realpath -e -- "$import_stub_tool")"

  for path in "$generated_config_include" "$host_args_file" "$provider" "$sdk_toolchain"; do
    [[ -e $path ]] || { printf 'required host input is missing: %s\n' "$path" >&2; exit 2; }
  done
  [[ -x $host_thunkgen && ! -d $host_thunkgen ]] || { printf 'host thunkgen is not executable: %s\n' "$host_thunkgen" >&2; exit 2; }
  [[ -x $import_stub_tool && ! -d $import_stub_tool ]] || { printf 'import-stub tool is not executable: %s\n' "$import_stub_tool" >&2; exit 2; }
  [[ -f $provider && ! -d $provider ]] || { printf 'provider is not a regular file: %s\n' "$provider" >&2; exit 2; }
  [[ -d $generated_config_include ]] || { printf 'generated-config include is not a directory: %s\n' "$generated_config_include" >&2; exit 2; }
  [[ -f $host_args_file ]] || { printf 'host clang args file is not a regular file: %s\n' "$host_args_file" >&2; exit 2; }
  for profile_flag in '-mabi=linux64' '--target=wasm64-unknown-linux-musl' '-D__wasm_linux64__=1'; do
    if ! grep -Fxq -- "$profile_flag" "$host_args_file"; then
      printf 'host clang args file is not the expected Linux64 wasm64 profile (missing %s): %s\n' \
        "$profile_flag" "$host_args_file" >&2
      exit 2
    fi
  done

  host_arch="$(uname -m)"
  thunkgen_file="$(file -b -- "$host_thunkgen")"
  case "$host_arch:$thunkgen_file" in
    x86_64:*"ELF 64-bit"*"x86-64"* | amd64:*"ELF 64-bit"*"x86-64"*) ;;
    *) printf 'host thunkgen must be native x86-64 (host=%s, file=%s)\n' "$host_arch" "$thunkgen_file" >&2; exit 2 ;;
  esac

  linker_response="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials/startup-sysroot/lib/wasm-linux-executable.rsp"
  [[ -f $linker_response ]] || { printf 'SDK executable linker response is missing: %s\n' "$linker_response" >&2; exit 2; }
  max_memory_pages="$(python3 - "$linker_response" <<'PY'
import shlex
import sys
from pathlib import Path

tokens = shlex.split(Path(sys.argv[1]).read_text())
values = []
for index, token in enumerate(tokens):
    if token == "--max-memory":
        if index + 1 >= len(tokens):
            raise SystemExit("SDK --max-memory is missing its value")
        values.append(tokens[index + 1])
    elif token.startswith("--max-memory="):
        values.append(token.split("=", 1)[1])
if len(values) != 1 or not values[0].isdigit() or int(values[0]) == 0 or int(values[0]) % 65536:
    raise SystemExit("SDK response must contain exactly one byte-aligned positive --max-memory value")
print(int(values[0]) // 65536)
PY
)"

  provider_material="$build_dir/provider"
  mkdir -p -- "$provider_material"
  python3 "$prototype_root/scripts/prepare-thunk-provider.py" \
    --import-stub-tool "$import_stub_tool" --provider "$provider" \
    --stub-output "$provider_material/runtime-provider.stub" \
    --allow-output "$provider_material/runtime-provider-data-imports.allow"

  host_build="$build_dir/host"
  cmake -S "$libz_source" -B "$host_build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE:FILEPATH="$sdk_toolchain" \
    -DFEX_LIBZ_THUNK_SIDE:STRING=host \
    -DFEX_SOURCE_ROOT:PATH="$fex_source" \
    -DFEX_WASM_JIT_SOURCE_ROOT:PATH="$prototype_root" \
    -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen" \
    -DFEX_X86_DEV_ROOTFS:PATH="$x86_dev_rootfs" \
    -DFEX_ZLIB_SOURCE_ROOT:PATH="$source_root" \
    -DFEX_WASM64_SDK_ROOT:PATH="$sdk_root" \
    -DFEX_WASM_MAX_MEMORY_PAGES:STRING="$max_memory_pages" \
    -DFEX_GENERATED_CONFIG_INCLUDE:PATH="$generated_config_include" \
    -DFEX_THUNKGEN_HOST_ARGS_FILE:FILEPATH="$host_args_file" \
    -DFEX_WASM_HOST_THUNK_STUB:FILEPATH="$provider_material/runtime-provider.stub" \
    -DCMAKE_BUILD_TYPE:STRING=Release
  cmake --build "$host_build" --target z-host-64 z-inflate-stream-engine-obj z-deflate-stream-engine-obj z-copy-stream-engine-obj z-gzip-stream-engine-obj --parallel "$jobs"
  printf 'Host Wasm thunk: %s\n' "$host_build/HostLibs_64/libz-host.so"
  file "$host_build/HostLibs_64/libz-host.so"
  sha256sum "$host_build/HostLibs_64/libz-host.so"
  printf 'Internal inflate engine object: %s\n' "$host_build/CMakeFiles/z-inflate-stream-engine-obj.dir/InflateStream.cpp.o"
  file "$host_build/CMakeFiles/z-inflate-stream-engine-obj.dir/InflateStream.cpp.o"
  sha256sum "$host_build/CMakeFiles/z-inflate-stream-engine-obj.dir/InflateStream.cpp.o"
  printf 'Internal deflate engine object: %s\n' "$host_build/CMakeFiles/z-deflate-stream-engine-obj.dir/DeflateStream.cpp.o"
  file "$host_build/CMakeFiles/z-deflate-stream-engine-obj.dir/DeflateStream.cpp.o"
  sha256sum "$host_build/CMakeFiles/z-deflate-stream-engine-obj.dir/DeflateStream.cpp.o"
  printf 'Internal copy engine object: %s\n' "$host_build/CMakeFiles/z-copy-stream-engine-obj.dir/CopyStream.cpp.o"
  file "$host_build/CMakeFiles/z-copy-stream-engine-obj.dir/CopyStream.cpp.o"
  sha256sum "$host_build/CMakeFiles/z-copy-stream-engine-obj.dir/CopyStream.cpp.o"
  printf 'Internal gzip engine object: %s\n' "$host_build/CMakeFiles/z-gzip-stream-engine-obj.dir/GzipStream.cpp.o"
  file "$host_build/CMakeFiles/z-gzip-stream-engine-obj.dir/GzipStream.cpp.o"
  sha256sum "$host_build/CMakeFiles/z-gzip-stream-engine-obj.dir/GzipStream.cpp.o"
fi

if [[ $side == guest || $side == all ]]; then
  native_cxx="${CXX:-c++}"
  native_cxx="$(realpath -e -- "$(command -v "$native_cxx")")"
  native_triple="$("$native_cxx" -dumpmachine)"
  case "$native_triple" in
    x86_64*|amd64*) ;;
    *) printf 'guest thunk build needs a native x86-64 C++ compiler, got %s\n' "$native_triple" >&2; exit 2 ;;
  esac

  guest_build="$build_dir/guest"
  cmake -S "$libz_source" -B "$guest_build" -G Ninja \
    -DFEX_LIBZ_THUNK_SIDE:STRING=guest \
    -DFEX_SOURCE_ROOT:PATH="$fex_source" \
    -DFEX_WASM_JIT_SOURCE_ROOT:PATH="$prototype_root" \
    -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen" \
    -DFEX_X86_DEV_ROOTFS:PATH="$x86_dev_rootfs" \
    -DFEX_ZLIB_SOURCE_ROOT:PATH="$source_root" \
    -DCMAKE_SYSROOT:PATH="$x86_dev_rootfs" \
    -DCMAKE_CXX_COMPILER:FILEPATH="$native_cxx" \
    -DCMAKE_BUILD_TYPE:STRING=Release
  cmake --build "$guest_build" --target z-guest libz-inflate-stream-consumer \
    libz-symbol-version-base-consumer z-symbol-version-intermediate \
    libz-dictionary-stream-consumer libz-deflate-params-consumer \
    libz-deflate-params-native-reference libz-deflate-bound-consumer \
    libz-deflate-bound-native-reference libz-deflate-pending-consumer \
    libz-deflate-pending-native-reference libz-copy-stream-consumer \
    libz-copy-stream-native-reference libz-gzip-stream-consumer \
    libz-gzip-stream-native-reference libz-gzip-char-consumer \
    libz-gzip-char-native-reference libz-gzip-seek-consumer \
    libz-gzip-seek-native-reference libz-gzip-control-consumer \
    libz-gzip-control-native-reference libz-gzip-error-consumer \
    libz-gzip-error-native-reference libz-gzip-errno-consumer \
    libz-gzip-errno-native-reference libz-gzip-flush-consumer \
    libz-gzip-flush-native-reference libz-gzip-puts-consumer \
    libz-gzip-puts-native-reference libz-gzip-ungetc-consumer \
    libz-gzip-ungetc-native-reference libz-gzip-printf-consumer \
    libz-gzip-printf-native-reference libz-gzip-config-consumer \
    libz-gzip-config-native-reference libz-gzip-gets-consumer \
    libz-gzip-gets-native-reference libz-gzip-close-mode-consumer \
    libz-gzip-close-mode-native-reference libz-gzip-runtime-consumer \
    libz-gzip-runtime-native-reference --parallel "$jobs"
  printf 'Guest x86-64 thunk: %s\n' "$guest_build/libz-guest.so"
  file "$guest_build/libz-guest.so"
  sha256sum "$guest_build/libz-guest.so"
  printf 'Guest Base-symbol consumer: %s\n' "$guest_build/bin/libz-symbol-version-base-consumer"
  file "$guest_build/bin/libz-symbol-version-base-consumer"
  sha256sum "$guest_build/bin/libz-symbol-version-base-consumer"
  printf 'Guest versioned intermediate DSO: %s\n' "$guest_build/libz-symbol-version-intermediate.so"
  file "$guest_build/libz-symbol-version-intermediate.so"
  sha256sum "$guest_build/libz-symbol-version-intermediate.so"
  readelf --version-info "$guest_build/libz-symbol-version-intermediate.so" | sed -n '/Version needs section/,$p'
  printf 'Guest streaming consumer: %s\n' "$guest_build/bin/libz-inflate-stream-consumer"
  file "$guest_build/bin/libz-inflate-stream-consumer"
  sha256sum "$guest_build/bin/libz-inflate-stream-consumer"
  readelf -d "$guest_build/bin/libz-inflate-stream-consumer" | grep NEEDED || true
  printf 'Guest dictionary streaming consumer: %s\n' "$guest_build/bin/libz-dictionary-stream-consumer"
  file "$guest_build/bin/libz-dictionary-stream-consumer"
  sha256sum "$guest_build/bin/libz-dictionary-stream-consumer"
  readelf -d "$guest_build/bin/libz-dictionary-stream-consumer" | grep NEEDED || true
  printf 'Guest deflateParams consumer: %s\n' "$guest_build/bin/libz-deflate-params-consumer"
  file "$guest_build/bin/libz-deflate-params-consumer"
  sha256sum "$guest_build/bin/libz-deflate-params-consumer"
  printf 'Pinned native deflateParams reference: %s\n' "$guest_build/bin/libz-deflate-params-native-reference"
  file "$guest_build/bin/libz-deflate-params-native-reference"
  sha256sum "$guest_build/bin/libz-deflate-params-native-reference"
  readelf -d "$guest_build/bin/libz-deflate-params-consumer" | grep NEEDED || true
  printf 'Guest deflateBound consumer: %s\n' "$guest_build/bin/libz-deflate-bound-consumer"
  file "$guest_build/bin/libz-deflate-bound-consumer"
  sha256sum "$guest_build/bin/libz-deflate-bound-consumer"
  printf 'Pinned native deflateBound reference: %s\n' "$guest_build/bin/libz-deflate-bound-native-reference"
  file "$guest_build/bin/libz-deflate-bound-native-reference"
  sha256sum "$guest_build/bin/libz-deflate-bound-native-reference"
  readelf -d "$guest_build/bin/libz-deflate-bound-consumer" | grep NEEDED || true
  bound_versions="$(readelf --version-info "$guest_build/bin/libz-deflate-bound-consumer")"
  if ! printf '%s\n' "$bound_versions" | grep -Fq 'ZLIB_1.2.0'; then
    printf 'deflateBound consumer is missing its expected ZLIB_1.2.0 dependency\n' >&2
    exit 1
  fi
  printf 'Guest deflatePending consumer: %s\n' "$guest_build/bin/libz-deflate-pending-consumer"
  file "$guest_build/bin/libz-deflate-pending-consumer"
  sha256sum "$guest_build/bin/libz-deflate-pending-consumer"
  printf 'Pinned native deflatePending reference: %s\n' "$guest_build/bin/libz-deflate-pending-native-reference"
  file "$guest_build/bin/libz-deflate-pending-native-reference"
  sha256sum "$guest_build/bin/libz-deflate-pending-native-reference"
  readelf -d "$guest_build/bin/libz-deflate-pending-consumer" | grep NEEDED || true
  pending_versions="$(readelf --version-info "$guest_build/bin/libz-deflate-pending-consumer")"
  if ! printf '%s\n' "$pending_versions" | grep -Fq 'ZLIB_1.2.5.1'; then
    printf 'deflatePending consumer is missing its expected ZLIB_1.2.5.1 dependency\n' >&2
    exit 1
  fi
  printf 'Guest stream-copy consumer: %s\n' "$guest_build/bin/libz-copy-stream-consumer"
  file "$guest_build/bin/libz-copy-stream-consumer"
  sha256sum "$guest_build/bin/libz-copy-stream-consumer"
  readelf -d "$guest_build/bin/libz-copy-stream-consumer" | grep NEEDED || true
  printf 'Pinned native stream-copy reference: %s\n' "$guest_build/bin/libz-copy-stream-native-reference"
  file "$guest_build/bin/libz-copy-stream-native-reference"
  sha256sum "$guest_build/bin/libz-copy-stream-native-reference"
  printf 'Guest gzip-stream consumer: %s\n' "$guest_build/bin/libz-gzip-stream-consumer"
  file "$guest_build/bin/libz-gzip-stream-consumer"
  sha256sum "$guest_build/bin/libz-gzip-stream-consumer"
  readelf -d "$guest_build/bin/libz-gzip-stream-consumer" | grep NEEDED || true
  printf 'Pinned native gzip-stream reference: %s\n' "$guest_build/bin/libz-gzip-stream-native-reference"
  file "$guest_build/bin/libz-gzip-stream-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-stream-native-reference"
  printf 'Guest gzip-character consumer: %s\n' "$guest_build/bin/libz-gzip-char-consumer"
  file "$guest_build/bin/libz-gzip-char-consumer"
  sha256sum "$guest_build/bin/libz-gzip-char-consumer"
  printf 'Pinned native gzip-character reference: %s\n' "$guest_build/bin/libz-gzip-char-native-reference"
  file "$guest_build/bin/libz-gzip-char-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-char-native-reference"
  printf 'Guest gzip-seek consumer: %s\n' "$guest_build/bin/libz-gzip-seek-consumer"
  file "$guest_build/bin/libz-gzip-seek-consumer"
  sha256sum "$guest_build/bin/libz-gzip-seek-consumer"
  printf 'Pinned native gzip-seek reference: %s\n' "$guest_build/bin/libz-gzip-seek-native-reference"
  file "$guest_build/bin/libz-gzip-seek-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-seek-native-reference"
  printf 'Guest gzip-control consumer: %s\n' "$guest_build/bin/libz-gzip-control-consumer"
  file "$guest_build/bin/libz-gzip-control-consumer"
  sha256sum "$guest_build/bin/libz-gzip-control-consumer"
  printf 'Pinned native gzip-control reference: %s\n' "$guest_build/bin/libz-gzip-control-native-reference"
  file "$guest_build/bin/libz-gzip-control-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-control-native-reference"
  printf 'Guest gzip-error consumer: %s\n' "$guest_build/bin/libz-gzip-error-consumer"
  file "$guest_build/bin/libz-gzip-error-consumer"
  sha256sum "$guest_build/bin/libz-gzip-error-consumer"
  printf 'Pinned native gzip-error reference: %s\n' "$guest_build/bin/libz-gzip-error-native-reference"
  file "$guest_build/bin/libz-gzip-error-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-error-native-reference"
  printf 'Guest gzip errno consumer: %s\n' "$guest_build/bin/libz-gzip-errno-consumer"
  file "$guest_build/bin/libz-gzip-errno-consumer"
  sha256sum "$guest_build/bin/libz-gzip-errno-consumer"
  printf 'Pinned native gzip errno reference: %s\n' "$guest_build/bin/libz-gzip-errno-native-reference"
  file "$guest_build/bin/libz-gzip-errno-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-errno-native-reference"
  printf 'Guest gzip flush consumer: %s\n' "$guest_build/bin/libz-gzip-flush-consumer"
  file "$guest_build/bin/libz-gzip-flush-consumer"
  sha256sum "$guest_build/bin/libz-gzip-flush-consumer"
  printf 'Pinned native gzip flush reference: %s\n' "$guest_build/bin/libz-gzip-flush-native-reference"
  file "$guest_build/bin/libz-gzip-flush-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-flush-native-reference"
  printf 'Guest gzip puts consumer: %s\n' "$guest_build/bin/libz-gzip-puts-consumer"
  file "$guest_build/bin/libz-gzip-puts-consumer"
  sha256sum "$guest_build/bin/libz-gzip-puts-consumer"
  printf 'Pinned native gzip puts reference: %s\n' "$guest_build/bin/libz-gzip-puts-native-reference"
  file "$guest_build/bin/libz-gzip-puts-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-puts-native-reference"
  printf 'Guest gzip ungetc consumer: %s\n' "$guest_build/bin/libz-gzip-ungetc-consumer"
  file "$guest_build/bin/libz-gzip-ungetc-consumer"
  sha256sum "$guest_build/bin/libz-gzip-ungetc-consumer"
  printf 'Pinned native gzip ungetc reference: %s\n' "$guest_build/bin/libz-gzip-ungetc-native-reference"
  file "$guest_build/bin/libz-gzip-ungetc-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-ungetc-native-reference"
  printf 'Guest gzip printf consumer: %s\n' "$guest_build/bin/libz-gzip-printf-consumer"
  file "$guest_build/bin/libz-gzip-printf-consumer"
  sha256sum "$guest_build/bin/libz-gzip-printf-consumer"
  printf 'Pinned native gzip printf reference: %s\n' "$guest_build/bin/libz-gzip-printf-native-reference"
  file "$guest_build/bin/libz-gzip-printf-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-printf-native-reference"
  printf 'Guest gzip configuration consumer: %s\n' "$guest_build/bin/libz-gzip-config-consumer"
  file "$guest_build/bin/libz-gzip-config-consumer"
  sha256sum "$guest_build/bin/libz-gzip-config-consumer"
  readelf -d "$guest_build/bin/libz-gzip-config-consumer" | grep NEEDED || true
  printf 'Pinned native gzip configuration reference: %s\n' "$guest_build/bin/libz-gzip-config-native-reference"
  file "$guest_build/bin/libz-gzip-config-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-config-native-reference"
  printf 'Guest gzip line-input consumer: %s\n' "$guest_build/bin/libz-gzip-gets-consumer"
  file "$guest_build/bin/libz-gzip-gets-consumer"
  sha256sum "$guest_build/bin/libz-gzip-gets-consumer"
  readelf -d "$guest_build/bin/libz-gzip-gets-consumer" | grep NEEDED || true
  printf 'Pinned native gzip line-input reference: %s\n' "$guest_build/bin/libz-gzip-gets-native-reference"
  file "$guest_build/bin/libz-gzip-gets-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-gets-native-reference"
  printf 'Guest gzip mode-specific-close consumer: %s\n' "$guest_build/bin/libz-gzip-close-mode-consumer"
  file "$guest_build/bin/libz-gzip-close-mode-consumer"
  sha256sum "$guest_build/bin/libz-gzip-close-mode-consumer"
  printf 'Pinned native gzip mode-specific-close reference: %s\n' "$guest_build/bin/libz-gzip-close-mode-native-reference"
  file "$guest_build/bin/libz-gzip-close-mode-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-close-mode-native-reference"
  printf 'Guest gzip runtime integration consumer: %s\n' "$guest_build/bin/libz-gzip-runtime-consumer"
  file "$guest_build/bin/libz-gzip-runtime-consumer"
  sha256sum "$guest_build/bin/libz-gzip-runtime-consumer"
  printf 'Pinned native gzip runtime integration reference: %s\n' "$guest_build/bin/libz-gzip-runtime-native-reference"
  file "$guest_build/bin/libz-gzip-runtime-native-reference"
  sha256sum "$guest_build/bin/libz-gzip-runtime-native-reference"
  readelf -d "$guest_build/bin/libz-gzip-runtime-consumer" | grep -F 'libz.so.1'
  runtime_versions="$(readelf --version-info "$guest_build/bin/libz-gzip-runtime-consumer")"
  for version in ZLIB_1.2.2.3 ZLIB_1.2.3.5; do
    if ! printf '%s\n' "$runtime_versions" | grep -Fq "$version"; then
      printf 'gzip runtime consumer is missing a required zlib symbol version: %s\n' "$version" >&2
      exit 1
    fi
  done
  printf 'Guest gzip API exports:\n'
  guest_symbols="$(nm -D --defined-only "$guest_build/libz-guest.so")"
  if printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]]FEXWasmGzip[^[:space:]]*Bridge$'; then
    printf 'private gzip bridge alias leaked from guest DSO\n' >&2
    exit 1
  fi
  for symbol in gzbuffer gzclose gzclose_r gzclose_w gzdirect gzdopen gzerror gzflush gzgets gzprintf gzputs gzread gzseek64 gzsetparams gzungetc gzvprintf gzwrite; do
    if ! printf '%s\n' "$guest_symbols" | grep -Eq "[[:space:]]${symbol}(@@[^[:space:]]+)?$"; then
      printf 'standard gzip symbol is missing from guest DSO: %s\n' "$symbol" >&2
      exit 1
    fi
  done
  if ! printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]]deflateParams$'; then
    printf 'standard Base-version deflateParams symbol is missing or unexpectedly versioned\n' >&2
    exit 1
  fi
  if printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]](FEXWasmDeflateParamsBridge|fexfn_pack_FEXWasmDeflateParamsBridge)$'; then
    printf 'private deflateParams bridge alias leaked from guest DSO\n' >&2
    exit 1
  fi
  printf '%s\n' "$guest_symbols" | grep -E '[[:space:]]deflateParams$'
  if ! printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]]deflateBound@@ZLIB_1\.2\.0$'; then
    printf 'standard ZLIB_1.2.0 deflateBound symbol is missing or has the wrong version\n' >&2
    exit 1
  fi
  if printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]](FEXWasmDeflateBoundBridge|fexfn_pack_FEXWasmDeflateBoundBridge)$'; then
    printf 'private deflateBound bridge alias leaked from guest DSO\n' >&2
    exit 1
  fi
  printf '%s\n' "$guest_symbols" | grep -E '[[:space:]]deflateBound@@ZLIB_1\.2\.0$'
  if ! printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]]deflatePending@@ZLIB_1\.2\.5\.1$'; then
    printf 'standard ZLIB_1.2.5.1 deflatePending symbol is missing or has the wrong version\n' >&2
    exit 1
  fi
  if printf '%s\n' "$guest_symbols" | grep -Eq '[[:space:]](FEXWasmDeflatePendingBridge|fexfn_pack_FEXWasmDeflatePendingBridge)(@@?[^[:space:]]+)?$'; then
    printf 'private deflatePending bridge alias leaked from guest DSO\n' >&2
    exit 1
  fi
  printf '%s\n' "$guest_symbols" | grep -E '[[:space:]]deflatePending@@ZLIB_1\.2\.5\.1$'
  printf '%s\n' "$guest_symbols" | grep -E '[[:space:]](gzbuffer|gzclose|gzclose_r|gzclose_w|gzdirect|gzdopen|gzerror|gzflush|gzgets|gzprintf|gzputs|gzread|gzseek64|gzsetparams|gzungetc|gzvprintf|gzwrite)(@@[^[:space:]]+)?$'
fi

if [[ -n "$deployment_dir" ]]; then
  host_artifact="$build_dir/host/HostLibs_64/libz-host.so"
  guest_artifact="$build_dir/guest/libz-guest.so"
  consumer_artifact="$build_dir/guest/bin/libz-gzip-runtime-consumer"
  for artifact in "$host_artifact" "$guest_artifact" "$consumer_artifact" "$provider"; do
    [[ -s $artifact ]] || { printf 'deployment input is missing: %s\n' "$artifact" >&2; exit 2; }
  done

  deployment_staging="${deployment_dir}.tmp.$BASHPID"
  [[ ! -e $deployment_staging ]] || { printf 'deployment staging path already exists: %s\n' "$deployment_staging" >&2; exit 2; }
  cleanup_deployment_staging() {
    python3 - "$deployment_staging" <<'PY'
import shutil
import sys
from pathlib import Path
path = Path(sys.argv[1])
if path.is_dir() and not path.is_symlink():
    shutil.rmtree(path)
elif path.exists() or path.is_symlink():
    path.unlink()
PY
  }
  trap cleanup_deployment_staging EXIT
  mkdir -p -- "$deployment_staging/HostThunks" "$deployment_staging/GuestRootFS/usr/lib" \
    "$deployment_staging/GuestRootFS/usr/bin"
  cp -- "$host_artifact" "$deployment_staging/HostThunks/libz-host.so"
  cp -- "$guest_artifact" "$deployment_staging/GuestRootFS/usr/lib/libz.so.1"
  ln -s -- libz.so.1 "$deployment_staging/GuestRootFS/usr/lib/libz.so"
  cp -- "$consumer_artifact" "$deployment_staging/GuestRootFS/usr/bin/libz-gzip-runtime-consumer"

  python3 - "$deployment_staging" "$libz_source" "$zlib_archive" "$provider" <<'PY'
import hashlib
import json
import os
import sys
from pathlib import Path

root, source, zlib_archive, provider = map(Path, sys.argv[1:])
files = {
    "HostThunks/libz-host.so": root / "HostThunks/libz-host.so",
    "GuestRootFS/usr/lib/libz.so.1": root / "GuestRootFS/usr/lib/libz.so.1",
    "GuestRootFS/usr/lib/libz.so": root / "GuestRootFS/usr/lib/libz.so",
    "GuestRootFS/usr/bin/libz-gzip-runtime-consumer": root / "GuestRootFS/usr/bin/libz-gzip-runtime-consumer",
}
records = {}
for name, path in files.items():
    data_path = path.resolve(strict=True)
    records[name] = {
        "sha256": hashlib.sha256(data_path.read_bytes()).hexdigest(),
        "size": data_path.stat().st_size,
        "symlink_target": os.readlink(path) if path.is_symlink() else None,
    }
source_names = (
    "libz_interface.cpp", "libz_Host.cpp", "libz_Guest.cpp", "InflateStream.h",
    "InflateStream.cpp", "DeflateStream.cpp", "CopyStream.cpp", "StreamRegistry.h",
    "GuestAllocator.cpp", "GuestAllocator.h", "GuestAllocatorPackets.h",
    "GzipStream.cpp", "GzipStream.h", "DeflateParamsGuestTest.cpp",
    "DeflateBoundGuestTest.cpp", "DeflatePendingGuestTest.cpp",
    "libz_guest.map", "CMakeLists.txt", "GzipRuntimeGuestTest.cpp",
)
source_hashes = {
    name: hashlib.sha256((source / name).read_bytes()).hexdigest()
    for name in source_names
}
manifest = {
    "schema_version": 1,
    "profile": {"guest": "x86_64-linux-gnu", "host": "wasm64-linux64"},
    "host_thunk": {
        "component": "libz",
        "path": "HostThunks/libz-host.so",
        "fex_config_key": "ThunkHostLibs",
        "fex_export": "fexthunks_exports_libz",
    },
    "guest_library": {
        "path": "GuestRootFS/usr/lib/libz.so.1",
        "soname": "libz.so.1",
        "development_symlink": "GuestRootFS/usr/lib/libz.so",
        "symbol_versions": ["ZLIB_1.2.2.3", "ZLIB_1.2.3.5", "ZLIB_1.2.5.1"],
    },
    "consumer": {
        "path": "GuestRootFS/usr/bin/libz-gzip-runtime-consumer",
        "needed": "libz.so.1",
        "expected_stdout": "LIBZ_GZIP_RUNTIME_INTEGRATION_OK\n",
        "expected_exit_code": 7,
    },
    "install_instructions": {
        "host": "Install HostThunks/libz-host.so in the directory configured by FEX ThunkHostLibs.",
        "guest": "Place GuestRootFS contents in the x86-64 guest rootfs and ensure /usr/lib is searched by the guest dynamic loader.",
    },
    "build_inputs": {
        "provider": str(provider),
        "provider_sha256": hashlib.sha256(provider.read_bytes()).hexdigest(),
        "zlib_1_3_1_archive_sha256": hashlib.sha256(zlib_archive.read_bytes()).hexdigest(),
        "source_sha256": source_hashes,
    },
    "files": records,
}
(root / "deployment-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
PY

  [[ ! -e $deployment_dir ]] || { printf 'deployment directory appeared during staging: %s\n' "$deployment_dir" >&2; exit 2; }
  mv -T -- "$deployment_staging" "$deployment_dir"
  trap - EXIT
  printf 'Deployment bundle: %s\n' "$deployment_dir"
  sha256sum -- "$deployment_dir/HostThunks/libz-host.so" \
    "$deployment_dir/GuestRootFS/usr/lib/libz.so.1" \
    "$deployment_dir/GuestRootFS/usr/bin/libz-gzip-runtime-consumer" \
    "$deployment_dir/deployment-manifest.json"
fi
