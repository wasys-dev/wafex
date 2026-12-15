#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
fixture_dir="$script_dir/../test/fixtures"
sdk_root="/nix/store/vbx25l1g1zgdwfbxi007q20qf4pwbr19-linux-wasm-dynamic-sdk-wasm64"
runtime_assets="/nix/store/a8c526a6fbpw9kacp3cj4s6dgp06r9hc-linux-wasm-runtime-assets-wasm64"
kernel_js="/tmp/linux-wasm-c5debac-worker-publication-runtime-20261113/dist/index.js"
fex_build="/tmp/fex-main-mawk-division-20261113/fex-build"
work_dir=""
timeout_seconds=300
iconv_binary="/usr/bin/iconv"
gconv_dir="/usr/lib/x86_64-linux-gnu/gconv"

usage() {
  cat <<'EOF'
Usage: run-gnu-iconv-linux-fex.sh --work-dir ABSOLUTE_PATH [options]

Run the unmodified host /usr/bin/iconv as a dynamically linked x86-64 guest.
The script stages iconv's actual readelf/ldd dependencies and the UTF-16 gconv
cache/module observed by native strace. It checks binary UTF-8 -> UTF-16LE
output and the reverse conversion against native iconv byte-for-byte.

Options default to the frozen validation inputs:
  --sdk-root PATH       SDK used by the FEX build
  --runtime-assets PATH Linux/Wasm runtime assets
  --kernel-js PATH      matching Linux/Wasm runtime module
  --fex-build PATH      frozen FEX build directory
  --iconv-binary PATH   host iconv executable (default /usr/bin/iconv)
  --gconv-dir PATH      host glibc gconv directory
  --timeout-seconds N   per-run watchdog (default 300)
EOF
}

fail() {
  printf 'run-gnu-iconv-linux-fex: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --work-dir | --sdk-root | --runtime-assets | --kernel-js | --fex-build | --iconv-binary | --gconv-dir | --timeout-seconds)
    (($# >= 2)) || { usage >&2; exit 2; }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
      --work-dir) work_dir="$value" ;;
      --sdk-root) sdk_root="$value" ;;
      --runtime-assets) runtime_assets="$value" ;;
      --kernel-js) kernel_js="$value" ;;
      --fex-build) fex_build="$value" ;;
      --iconv-binary) iconv_binary="$value" ;;
      --gconv-dir) gconv_dir="$value" ;;
      --timeout-seconds) timeout_seconds="$value" ;;
    esac
    ;;
  -h | --help) usage; exit 0 ;;
  *) fail "unknown argument: $1" ;;
  esac
done

[[ -n $work_dir && $work_dir == /* ]] || fail '--work-dir must be an absolute path'
[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail '--timeout-seconds must be a positive decimal integer'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail '--timeout-seconds must be greater than zero'
for tool in realpath readelf ldd install mkdir sha256sum find awk sort grep sed head cmp strace; do
  command -v "$tool" >/dev/null 2>&1 || fail "missing required host tool: $tool"
done
[[ -x $iconv_binary ]] || fail "iconv binary is not executable: $iconv_binary"
sdk_root="$(realpath -e -- "$sdk_root")" || fail 'SDK root does not exist'
runtime_assets="$(realpath -e -- "$runtime_assets")" || fail 'runtime assets do not exist'
kernel_js="$(realpath -e -- "$kernel_js")" || fail 'kernel module does not exist'
fex_build="$(realpath -e -- "$fex_build")" || fail 'FEX build does not exist'
iconv_binary="$(realpath -e -- "$iconv_binary")" || fail 'iconv binary does not exist'
gconv_dir="$(realpath -e -- "$gconv_dir")" || fail 'gconv directory does not exist'
work_dir="$(realpath -m -- "$work_dir")"
[[ $work_dir != / ]] || fail '--work-dir must not be /'
if [[ -e $work_dir ]]; then
  [[ -d $work_dir ]] || fail '--work-dir is not a directory'
  [[ -z $(find "$work_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || fail '--work-dir must be empty'
else
  mkdir -p -- "$work_dir"
fi

guest_header="$(readelf -h "$iconv_binary")" || fail 'cannot read iconv ELF header'
grep -Eiq 'Class:[[:space:]]+ELF64' <<<"$guest_header" || fail 'iconv must be ELF64'
grep -Eiq 'Machine:.*(X86-64|x86-64)' <<<"$guest_header" || fail 'iconv must target EM_X86_64'
guest_dynamic="$(readelf -dW "$iconv_binary")" || fail 'cannot read iconv dynamic section'
grep -q 'Shared library: \[libc\.so\.6\]' <<<"$guest_dynamic" || fail 'iconv does not declare its expected libc dependency'
guest_program_headers="$(readelf -lW "$iconv_binary")" || fail 'cannot read iconv program headers'
guest_interpreter="$(sed -n -E 's/.*Requesting program interpreter: ([^]]+)\].*/\1/p' <<<"$guest_program_headers" | head -n 1)"
[[ $guest_interpreter == /* ]] || fail 'iconv must have an absolute PT_INTERP'

# Native strace of both requested conversions observes only this cache and
# conversion module in addition to the ELF interpreter/libc dependency set.
gconv_cache="$gconv_dir/gconv-modules.cache"
utf16_module="$gconv_dir/UTF-16.so"
[[ -s $gconv_cache && -s $utf16_module ]] || fail 'the observed UTF-16 gconv cache/module is unavailable'

rootfs_input="$work_dir/rootfs-input"
mkdir -p -- "$rootfs_input/usr/bin" "$rootfs_input/tmp"
install -D -m 0755 -- "$iconv_binary" "$rootfs_input/usr/bin/iconv"

# Resolve only the executable's actual dynamic closure, with deterministic
# path order. The ELF interpreter is installed at the exact PT_INTERP path.
ldd_output="$(ldd "$iconv_binary")" || fail 'ldd failed for iconv'
grep -q 'not found' <<<"$ldd_output" && fail 'iconv has a missing host dynamic dependency'
mapfile -t dependency_paths < <(
  {
    printf '%s\n' "$guest_interpreter"
    awk '$2 == "=>" && $3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' <<<"$ldd_output"
  } | sort -u
)
for dependency in "${dependency_paths[@]}"; do
  resolved="$(realpath -e -- "$dependency")" || fail "dynamic dependency is missing: $dependency"
  install -D -m 0755 -- "$resolved" "$rootfs_input$dependency"
done

guest_gconv_dir="$rootfs_input/usr/lib/x86_64-linux-gnu/gconv"
mkdir -p -- "$guest_gconv_dir"
install -m 0644 -- "$gconv_cache" "$guest_gconv_dir/gconv-modules.cache"
install -m 0644 -- "$utf16_module" "$guest_gconv_dir/UTF-16.so"

utf8_input="$fixture_dir/iconv-utf8.txt"
expected_utf16le="$work_dir/expected-utf16le.bin"
expected_utf8="$work_dir/expected-utf8.txt"
native_trace_forward="$work_dir/native-forward.strace"
native_trace_reverse="$work_dir/native-reverse.strace"
if ! strace -f -e trace=openat,access,statx "$iconv_binary" -f UTF-8 -t UTF-16LE "$utf8_input" \
    >"$expected_utf16le" 2>"$native_trace_forward"; then
  fail 'native UTF-8 to UTF-16LE conversion failed'
fi
if ! strace -f -e trace=openat,access,statx "$iconv_binary" -f UTF-16LE -t UTF-8 "$expected_utf16le" \
    >"$expected_utf8" 2>"$native_trace_reverse"; then
  fail 'native UTF-16LE to UTF-8 conversion failed'
fi
cmp -s -- "$utf8_input" "$expected_utf8" || fail 'native reverse conversion did not reproduce the UTF-8 fixture'
grep -Fq "$gconv_cache" "$native_trace_forward" || fail 'native trace did not observe gconv-modules.cache'
grep -Fq "$utf16_module" "$native_trace_forward" || fail 'native trace did not observe UTF-16.so'
grep -Fq "$gconv_cache" "$native_trace_reverse" || fail 'reverse native trace did not observe gconv-modules.cache'
grep -Fq "$utf16_module" "$native_trace_reverse" || fail 'reverse native trace did not observe UTF-16.so'

install -m 0644 -- "$utf8_input" "$rootfs_input/tmp/iconv-utf8.txt"
install -m 0644 -- "$expected_utf16le" "$rootfs_input/tmp/iconv-utf16le.bin"

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"

manifest="$work_dir/manifest.txt"
{
  printf 'iconv=%s\nsdk=%s\nruntime_assets=%s\nkernel_js=%s\nfex_build=%s\n' \
    "$iconv_binary" "$sdk_root" "$runtime_assets" "$kernel_js" "$fex_build"
  printf 'gconv_cache=%s\nutf16_module=%s\n' "$gconv_cache" "$utf16_module"
  sha256sum "$iconv_binary" "$kernel_js" "$fex_binary" "$fex_server" \
    "$gconv_cache" "$utf16_module" "$utf8_input" "$expected_utf16le" "$expected_utf8"
} >"$manifest"

runner="$script_dir/run-linux-fex.sh"
run_case() {
  local label="$1"
  local expected_output="$2"
  shift 2
  local runner_args=()
  for guest_arg in "$@"; do
    runner_args+=(--guest-arg "$guest_arg")
  done
  local case_work="$work_dir/run-$label"
  local log="$work_dir/$label.log"
  printf 'Running GNU iconv %s case; log: %s\n' "$label" "$log"
  if "$runner" --sdk-root "$sdk_root" --runtime-assets "$runtime_assets" --kernel-js "$kernel_js" \
      --fex-build "$fex_build" --work-dir "$case_work" --timeout-seconds "$timeout_seconds" \
      --guest-rootfs "$rootfs_input" --guest-elf "$rootfs_input/usr/bin/iconv" "${runner_args[@]}" \
      --expected-stdout "$expected_output" --expected-exit 0 >"$log" 2>&1; then
    cat "$log"
  else
    local status=$?
    cat "$log" >&2
    return "$status"
  fi
}

run_case utf8-to-utf16le "$expected_utf16le" -f UTF-8 -t UTF-16LE /tmp/iconv-utf8.txt
run_case utf16le-to-utf8 "$expected_utf8" -f UTF-16LE -t UTF-8 /tmp/iconv-utf16le.bin
printf 'GNU_ICONV_GCONV_OK\n'
