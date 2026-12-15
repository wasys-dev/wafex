#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
fixture_dir="$script_dir/../test/fixtures"
sdk_root="/nix/store/vbx25l1g1zgdwfbxi007q20qf4pwbr19-linux-wasm-dynamic-sdk-wasm64"
runtime_assets="/nix/store/a8c526a6fbpw9kacp3cj4s6dgp06r9hc-linux-wasm-runtime-assets-wasm64"
kernel_js="/tmp/linux-wasm-c5debac-worker-publication-runtime-20261113/dist/index.js"
fex_build="/tmp/fex-main-modf-thunk-target-20261113/fex-build"
work_dir=""
timeout_seconds=300
diff_binary="/usr/bin/diff"

usage() {
  cat <<'EOF'
Usage: run-gnu-diff-linux-fex.sh --work-dir ABSOLUTE_PATH [options]

Run the unmodified host /usr/bin/diff as a normal dynamically linked x86-64
guest. Stage only diff and its actual readelf/ldd dependencies, then check the
native difference-output/exit-1 oracle and an identical-file exit-0 case.

Options default to the frozen validation inputs:
  --sdk-root PATH       SDK used by the FEX build
  --runtime-assets PATH Linux/Wasm runtime assets
  --kernel-js PATH      matching Linux/Wasm runtime module
  --fex-build PATH      frozen FEX build directory
  --diff-binary PATH    host diff executable (default /usr/bin/diff)
  --timeout-seconds N   per-run watchdog (default 300)
EOF
}

fail() {
  printf 'run-gnu-diff-linux-fex: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --work-dir | --sdk-root | --runtime-assets | --kernel-js | --fex-build | --diff-binary | --timeout-seconds)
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
      --diff-binary) diff_binary="$value" ;;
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
for tool in realpath readelf ldd install mkdir cp sha256sum find awk grep sed head; do
  command -v "$tool" >/dev/null 2>&1 || fail "missing required host tool: $tool"
done
[[ -x $diff_binary ]] || fail "diff binary is not executable: $diff_binary"
sdk_root="$(realpath -e -- "$sdk_root")" || fail 'SDK root does not exist'
runtime_assets="$(realpath -e -- "$runtime_assets")" || fail 'runtime assets do not exist'
kernel_js="$(realpath -e -- "$kernel_js")" || fail 'kernel module does not exist'
fex_build="$(realpath -e -- "$fex_build")" || fail 'FEX build does not exist'
diff_binary="$(realpath -e -- "$diff_binary")" || fail 'diff binary does not exist'
work_dir="$(realpath -m -- "$work_dir")"
[[ $work_dir != / ]] || fail '--work-dir must not be /'
if [[ -e $work_dir ]]; then
  [[ -d $work_dir ]] || fail '--work-dir is not a directory'
  [[ -z $(find "$work_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || fail '--work-dir must be empty'
else
  mkdir -p -- "$work_dir"
fi

guest_header="$(readelf -h "$diff_binary")" || fail 'cannot read diff ELF header'
grep -Eiq 'Class:[[:space:]]+ELF64' <<<"$guest_header" || fail '/usr/bin/diff must be ELF64'
grep -Eiq 'Machine:.*(X86-64|x86-64)' <<<"$guest_header" || fail '/usr/bin/diff must target EM_X86_64'
guest_dynamic="$(readelf -dW "$diff_binary")" || fail 'cannot read diff dynamic section'
grep -q 'Shared library: \[libc\.so\.6\]' <<<"$guest_dynamic" || fail 'diff does not declare its expected libc dependency'
guest_program_headers="$(readelf -lW "$diff_binary")" || fail 'cannot read diff program headers'
guest_interpreter="$(sed -n -E 's/.*Requesting program interpreter: ([^]]+)\].*/\1/p' <<<"$guest_program_headers" | head -n 1)"
[[ $guest_interpreter == /* ]] || fail 'diff must have an absolute PT_INTERP'

rootfs_input="$work_dir/rootfs-input"
mkdir -p -- "$rootfs_input/usr/bin" "$rootfs_input/tmp"
install -D -m 0755 -- "$diff_binary" "$rootfs_input/usr/bin/diff"

# Copy only the actual transitive loader closure, placing each dependency at
# the path the ELF loader requests. Resolve symlinks only for source bytes.
declare -A dependency_paths=()
dependency_paths["$guest_interpreter"]=1
ldd_output="$(ldd "$diff_binary")" || fail 'ldd failed for diff'
grep -q 'not found' <<<"$ldd_output" && fail 'diff has a missing host dynamic dependency'
while IFS= read -r dependency; do
  [[ -n $dependency ]] || continue
  dependency_paths["$dependency"]=1
done < <(awk '$2 == "=>" && $3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' <<<"$ldd_output")
for dependency in "${!dependency_paths[@]}"; do
  resolved="$(realpath -e -- "$dependency")" || fail "dynamic dependency is missing: $dependency"
  install -D -m 0755 -- "$resolved" "$rootfs_input$dependency"
done

install -m 0644 -- "$fixture_dir/gnu-diff-left.txt" "$rootfs_input/tmp/fex-diff-left.txt"
install -m 0644 -- "$fixture_dir/gnu-diff-right.txt" "$rootfs_input/tmp/fex-diff-right.txt"
install -m 0644 -- "$fixture_dir/gnu-diff-same.txt" "$rootfs_input/tmp/fex-diff-same.txt"

expected_different="$work_dir/expected-different.stdout"
expected_same="$work_dir/expected-same.stdout"
set +e
"$diff_binary" "$fixture_dir/gnu-diff-left.txt" "$fixture_dir/gnu-diff-right.txt" >"$expected_different"
oracle_different_status=$?
"$diff_binary" "$fixture_dir/gnu-diff-same.txt" "$fixture_dir/gnu-diff-same.txt" >"$expected_same"
oracle_same_status=$?
set -e
[[ $oracle_different_status == 1 ]] || fail "native diff oracle returned $oracle_different_status for differing files"
[[ $oracle_same_status == 0 && ! -s $expected_same ]] || fail 'native diff oracle failed the identical-file case'

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"

manifest="$work_dir/manifest.txt"
{
  printf 'diff=%s\n' "$diff_binary"
  printf 'sdk=%s\nruntime_assets=%s\nkernel_js=%s\nfex_build=%s\n' \
    "$sdk_root" "$runtime_assets" "$kernel_js" "$fex_build"
  printf 'native_diff_different_exit=%s\nnative_diff_same_exit=%s\n' \
    "$oracle_different_status" "$oracle_same_status"
  sha256sum "$diff_binary" "$kernel_js" "$fex_binary" "$fex_server"
  for dependency in "${!dependency_paths[@]}"; do
    sha256sum "$(realpath -e -- "$dependency")"
  done
  sha256sum "$fixture_dir/gnu-diff-left.txt" "$fixture_dir/gnu-diff-right.txt" "$fixture_dir/gnu-diff-same.txt" \
    "$expected_different" "$expected_same"
} >"$manifest"

runner="$script_dir/run-linux-fex.sh"
run_case() {
  local label="$1"
  local expected_output="$2"
  local expected_exit="$3"
  shift 3
  local case_work="$work_dir/run-$label"
  local log="$work_dir/$label.log"
  local runner_args=()
  for guest_arg in "$@"; do
    runner_args+=(--guest-arg "$guest_arg")
  done
  printf 'Running GNU diff %s case; log: %s\n' "$label" "$log"
  if "$runner" --sdk-root "$sdk_root" --runtime-assets "$runtime_assets" --kernel-js "$kernel_js" \
      --fex-build "$fex_build" --work-dir "$case_work" --timeout-seconds "$timeout_seconds" \
      --guest-rootfs "$rootfs_input" --guest-elf "$rootfs_input/usr/bin/diff" "${runner_args[@]}" \
      --expected-stdout "$expected_output" --expected-exit "$expected_exit" >"$log" 2>&1; then
    cat "$log"
  else
    local status=$?
    cat "$log" >&2
    return "$status"
  fi
}

run_case different "$expected_different" 1 /tmp/fex-diff-left.txt /tmp/fex-diff-right.txt
run_case same "$expected_same" 0 /tmp/fex-diff-same.txt /tmp/fex-diff-same.txt
printf 'GNU_DIFF_DYNAMIC_OK\n'
