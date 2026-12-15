#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
prototype_root="$(cd -- "$script_dir/.." && pwd)"
if [[ -n ${FEX_X86_SOURCE_DIR:-} ]]; then
  fex_source="$FEX_X86_SOURCE_DIR"
elif [[ -d "$script_dir/../External/FEX" ]]; then
  fex_source="$(cd -- "$script_dir/../External/FEX" && pwd)"
else
  fex_source="$(cd -- "$script_dir/../../FEX-wasm" && pwd)"
fi
guest_build_dir="${FEX_X86_GUEST_THUNKS_BUILD_DIR:-/tmp/fex-guest-thunks-x86-build}"
output_dir="${FEX_THUNK_OBJECT_CONSUMER_BUILD_DIR:-/tmp/fex-thunk-object-consumer}"
relro_mode="enabled"

usage() {
  cat <<'EOF'
Usage: build-thunk-object-consumer.sh [--fex-source PATH] \
                                     [--guest-build-dir PATH] \
                                     [--output-dir PATH] [--relro|--norelro]

Build a static-PIE C++ consumer against the real GuestLibs API and the normal
generated Guest.cpp.o wrapper/LOAD_LIB registration object. The existing
GuestLibs build must already be complete; this script does not regenerate it.
--norelro selects a NOMMU reference link without GNU_RELRO; it avoids glibc's
RELRO mprotect in the current reference path and does not add memory protection.
EOF
}

while (($#)); do
  case "$1" in
  --relro)
    relro_mode="enabled"
    shift
    ;;
  --norelro)
    relro_mode="disabled"
    shift
    ;;
  --fex-source | --guest-build-dir | --output-dir)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --fex-source) fex_source="$2" ;;
    --guest-build-dir) guest_build_dir="$2" ;;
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

for command_name in realpath uname g++ file readelf nm sha256sum grep rg; do
  command -v "$command_name" >/dev/null || {
    printf 'required command is missing: %s\n' "$command_name" >&2
    exit 2
  }
done

fex_source="$(realpath -e -- "$fex_source")"
guest_build_dir="$(realpath -e -- "$guest_build_dir")"
output_dir="$(realpath -m -- "$output_dir")"

case "$guest_build_dir/" in
/tmp/*) ;;
*)
  printf 'existing GuestLibs build must be under /tmp: %s\n' "$guest_build_dir" >&2
  exit 2
  ;;
esac
case "$output_dir/" in
/tmp/*) [[ $output_dir != /tmp ]] || { printf 'output directory must be a subdirectory of /tmp\n' >&2; exit 2; } ;;
*)
  printf 'output directory must be under /tmp: %s\n' "$output_dir" >&2
  exit 2
  ;;
esac

if [[ $(uname -m) != x86_64 ]]; then
  printf 'static guest consumer requires a native x86-64 compiler host\n' >&2
  exit 2
fi

api_header="$fex_source/ThunkLibs/libfex_thunk_test/api.h"
generated_interface="$guest_build_dir/gen/thunkgen_guest_libfex_thunk_test.inl"
guest_library="$guest_build_dir/libfex_thunk_test-guest.so"
object_root="$guest_build_dir/CMakeFiles/fex_thunk_test-guest.dir"
fixture="$prototype_root/test/fixtures/elf-thunk-objects.cpp"
output="$output_dir/elf-thunk-objects"
if [[ ! -f $api_header || ! -f $generated_interface || ! -f $guest_library || ! -f $fixture || ! -d $object_root ]]; then
  printf 'real GuestLibs API, built guest thunk, generated interface, or consumer source is missing\n' >&2
  exit 2
fi

mapfile -t guest_objects < <(find "$object_root" -type f -name Guest.cpp.o -print)
if ((${#guest_objects[@]} != 1)); then
  printf 'expected exactly one normal Guest.cpp.o under %s, found %d\n' "$object_root" "${#guest_objects[@]}" >&2
  exit 2
fi
guest_object="${guest_objects[0]}"
if ! nm --defined-only "$guest_object" | rg '[[:space:]]fexthunks_fex_loadlib$' >/dev/null ||
  ! readelf -S "$guest_object" | grep -Fq '.init_array'; then
  printf 'normal Guest.cpp.o is missing the LOAD_LIB registration bridge\n' >&2
  exit 2
fi

cxx="$(realpath -e -- "$(command -v g++)")"
cxx_target="$($cxx -dumpmachine)"
if [[ $cxx_target != x86_64* ]]; then
  printf 'consumer compiler must be native x86-64, got: %s\n' "$cxx_target" >&2
  exit 2
fi

mkdir -p -- "$output_dir"
printf 'Real GuestLibs API: %s\n' "$api_header"
printf 'Generated guest interface: %s\n' "$generated_interface"
printf 'Normal Guest.cpp.o: %s\n' "$guest_object"
printf 'Native C++ compiler: %s (%s)\n' "$cxx" "$cxx_target"
printf 'Static-PIE output: %s\n' "$output"
if [[ $relro_mode == disabled ]]; then
  printf 'NOMMU reference mode: GNU_RELRO disabled; no RELRO page protection is provided\n'
  relro_flags=(-Wl,-z,norelro)
else
  printf 'Link mode: GNU_RELRO enabled\n'
  relro_flags=()
fi

"$cxx" -std=gnu++20 -O2 -Wall -Wextra -Werror -fPIE -static-pie "${relro_flags[@]}" \
  -I"$fex_source/ThunkLibs/libfex_thunk_test" "$fixture" "$guest_object" -o "$output"

header="$(readelf -h "$output")"
if ! grep -Fq 'Class:                             ELF64' <<<"$header" ||
  ! grep -Fq 'Machine:                           Advanced Micro Devices X86-64' <<<"$header" ||
  ! grep -Fq 'Type:                              DYN (Position-Independent Executable file)' <<<"$header"; then
  printf 'output is not an x86-64 static PIE: %s\n' "$output" >&2
  printf '%s\n' "$header" >&2
  exit 1
fi

program_headers="$(readelf -l "$output")"
if grep -Fq 'INTERP' <<<"$program_headers"; then
  printf 'static-PIE output unexpectedly has a PT_INTERP segment: %s\n' "$output" >&2
  exit 1
fi
if [[ $relro_mode == disabled ]] && grep -Fq 'GNU_RELRO' <<<"$program_headers"; then
  printf 'NOMMU reference output unexpectedly contains GNU_RELRO: %s\n' "$output" >&2
  exit 1
fi

for symbol in GetDoubledValue MakeOpaqueType ReadOpaqueTypeData DestroyOpaqueType MakeUnionType GetUnionTypeA; do
  if ! nm --defined-only "$output" | rg "[[:space:]]${symbol}$" >/dev/null; then
    printf 'consumer is missing generated guest thunk symbol: %s\n' "$symbol" >&2
    exit 1
  fi
done

printf 'Built static-PIE guest object thunk consumer: %s\n' "$output"
file "$output"
sha256sum "$output"
readelf -h "$output"
readelf -l "$output"
