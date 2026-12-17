#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

sdk_root=""
runtime_assets=""
kernel_js=""
fex_build=""
work_dir=""
timeout_seconds=300
cpus=1
prepare_only=0
bundle_manifest=""
guest_elf=""
guest_name=""
guest_rootfs=""
binfmt_misc=0
disk_image=""
data_ext4=0
disk_image_option_seen=0
data_ext4_option_seen=0
expected_stdout=""
expected_exit=""
expected_exit_value=""
guest_args=()

usage() {
  cat <<'EOF'
Usage: run-linux-fex.sh --sdk-root PATH --runtime-assets PATH --kernel-js PATH \
                        --fex-build PATH --work-dir PATH [--timeout-seconds COUNT] \
                        [--cpus COUNT] [--prepare-only [--bundle-manifest PATH]] \
                        [--guest-elf PATH [--guest-name NAME]] [--guest-rootfs PATH] \
                        [--binfmt-misc] \
                        [--disk-image PATH | --data-ext4 PATH] \
                        [--guest-arg VALUE]... \
                        [--expected-stdout PATH] [--expected-exit 0..255]

Package the already-built Wafex binaries with a Linux init launcher and an
x86 guest ELF (ELF64/EM_X86_64 or ELF32/EM_386), then run the initramfs through
the Linux/Wasm runtime. Without
--guest-elf, the built-in static PIE fixture and its original output/exit checks
are used. An explicit --guest-rootfs copies that dependency tree into the
initramfs and permits guest ELFs with PT_INTERP and DT_NEEDED entries. The tree
is copied as supplied; the host root directory is not accepted. Run this script
inside the private SDK command environment. Work files are kept in the requested
directory. --binfmt-misc selects the private launcher which registers ELF64 and
ELF32 x86 binfmt_misc rules; without it, the ordinary launcher is unchanged.
The runtime defaults to one CPU. --cpus accepts decimal integers from 1
through 4294967295, the runtime's CPU-count field range. The watchdog defaults
to 300 seconds; an explicit timeout must be a positive base-10 integer.
Repeat --guest-arg to pass arguments verbatim to the guest program; an empty
value is a valid argument.
--guest-name requires --guest-elf and uses NAME as the program's basename
inside the initramfs. Use ASCII letters, digits, dots, underscores or hyphens.
--prepare-only assembles the same bundle without starting Linux. Standard
output gives the absolute initramfs path on the first line and, if supplied,
the effective disk path on the second line.
--bundle-manifest writes a new browser bundle JSON alongside preparation.
It requires the packaged kernel dist/index.js with its matching Wasm and bytes
module. An attached disk must fit the browser fixture's 64 MiB limit.
The manifest's parent directory must exist. The manifest records local paths.
Keep the work directory, kernel package and any original snapshot image in
place while using it. A writable ext4 image lives in the work directory.
At most one disk image may be supplied. --data-ext4 also adds an empty launcher
marker that mounts an ext4 disk at /mnt/data. --disk-image uses the runtime's
read-only first-disk snapshot mode. --data-ext4 instead creates a private,
exclusive work copy of the input image and passes that copy as a normal writable
disk; the input image is never modified.
EOF
}

fail() {
  printf 'run-linux-fex: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --binfmt-misc)
    binfmt_misc=1
    shift
    ;;
  --prepare-only)
    prepare_only=1
    shift
    ;;
  --sdk-root | --runtime-assets | --kernel-js | --fex-build | --work-dir | --timeout-seconds | --cpus | \
  --guest-elf | --guest-name | --guest-rootfs | --disk-image | --data-ext4 | --guest-arg | --expected-stdout | --expected-exit | --bundle-manifest)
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
    --timeout-seconds) timeout_seconds="$value" ;;
    --cpus) cpus="$value" ;;
    --guest-elf) guest_elf="$value" ;;
    --guest-name)
      if [[ ! $value =~ ^[0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._-]+$ ||
        $value == . || $value == .. || ${#value} -gt 255 ]]; then
        fail '--guest-name requires a safe ASCII basename'
      fi
      guest_name="$value"
      ;;
    --guest-rootfs) guest_rootfs="$value" ;;
    --disk-image)
      [[ -n $value ]] || fail '--disk-image requires a nonempty path'
      ((disk_image_option_seen == 0 && data_ext4_option_seen == 0)) ||
        fail '--disk-image and --data-ext4 are mutually exclusive and may appear only once'
      disk_image_option_seen=1
      disk_image="$value"
      ;;
    --data-ext4)
      [[ -n $value ]] || fail '--data-ext4 requires a nonempty path'
      ((disk_image_option_seen == 0 && data_ext4_option_seen == 0)) ||
        fail '--disk-image and --data-ext4 are mutually exclusive and may appear only once'
      data_ext4_option_seen=1
      data_ext4=1
      disk_image="$value"
      ;;
    --guest-arg) guest_args+=("$value") ;;
    --expected-stdout) expected_stdout="$value" ;;
    --expected-exit) expected_exit="$value" ;;
    --bundle-manifest)
      [[ -n $value ]] || fail '--bundle-manifest requires a nonempty path'
      bundle_manifest="$value"
      ;;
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

guest_path=/x86-write-exit.elf
if [[ -n $guest_name ]]; then
  [[ -n $guest_elf ]] || fail '--guest-name requires --guest-elf'
  guest_path="/.fex-test-program/$guest_name"
fi

if [[ -n $bundle_manifest ]]; then
  ((prepare_only)) || fail '--bundle-manifest requires --prepare-only'
  command -v python3 >/dev/null 2>&1 || fail 'python3 is required for --bundle-manifest'
  [[ ! -e $bundle_manifest && ! -L $bundle_manifest ]] || fail 'bundle manifest path already exists'
fi
if ((prepare_only)); then
  # Reserve stdout for the artifact paths, even if a build tool prints there.
  exec 3>&1 1>&2
fi

for name in sdk_root runtime_assets kernel_js fex_build work_dir; do
  if [[ -z ${!name} ]]; then
    printf 'required option is missing: --%s\n' "${name//_/-}" >&2
    usage >&2
    exit 2
  fi
done

[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail '--timeout-seconds must be a positive base-10 integer'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail '--timeout-seconds must be greater than zero'

cpu_digits="${cpus#"${cpus%%[!0]*}"}"
# Bound the significant digits before doing arithmetic on the input.
if [[ ! $cpus =~ ^[0-9]+$ || -z $cpu_digits || ${#cpu_digits} -gt 10 ]] ||
  ((10#$cpu_digits > 4294967295)); then
  fail '--cpus must be a decimal integer from 1 through 4294967295'
fi

if [[ -n $expected_exit ]]; then
  [[ $expected_exit =~ ^[0-9]+$ ]] || fail '--expected-exit must be a decimal integer from 0 through 255'
  expected_exit_value="${expected_exit#"${expected_exit%%[!0]*}"}"
  [[ -n $expected_exit_value ]] || expected_exit_value=0
  [[ ${#expected_exit_value} -le 3 ]] || fail '--expected-exit must be a decimal integer from 0 through 255'
  expected_exit_value=$((10#$expected_exit_value))
  ((expected_exit_value <= 255)) || fail '--expected-exit must be a decimal integer from 0 through 255'
fi

for tool in realpath find install timeout sed head grep chmod mkdir; do
  command -v "$tool" >/dev/null 2>&1 || fail "required host tool is missing: $tool"
done
if [[ -n $bundle_manifest ]]; then
  bundle_manifest="$(realpath -m -- "$bundle_manifest")"
  [[ -d ${bundle_manifest%/*}/ ]] || fail 'bundle manifest parent directory does not exist'
fi
host_cc="${HOST_CC:-cc}"
readelf_tool="${READELF:-readelf}"
command -v "$host_cc" >/dev/null 2>&1 || fail "host x86-64 compiler is missing: $host_cc"
command -v "$readelf_tool" >/dev/null 2>&1 || fail "host readelf is missing: $readelf_tool"

sdk_root="$(realpath -e -- "$sdk_root")"
runtime_assets="$(realpath -e -- "$runtime_assets")"
kernel_js="$(realpath -e -- "$kernel_js")"
fex_build="$(realpath -e -- "$fex_build")"
[[ $work_dir == /* ]] || fail '--work-dir must be an absolute path'
work_dir="$(realpath -m -- "$work_dir")"
[[ $work_dir != / ]] || fail '--work-dir must not be /'
if [[ -n $guest_elf ]]; then
  guest_elf="$(realpath -e -- "$guest_elf")" || fail "guest ELF does not exist: $guest_elf"
  [[ -f $guest_elf ]] || fail "guest ELF is not a regular file: $guest_elf"
fi
if [[ -n $guest_rootfs ]]; then
  guest_rootfs="$(realpath -e -- "$guest_rootfs")" || fail "guest rootfs does not exist: $guest_rootfs"
  [[ -d $guest_rootfs ]] || fail "guest rootfs is not a directory: $guest_rootfs"
  [[ $guest_rootfs != / ]] || fail '--guest-rootfs must be a staging directory, not the host root /'
  command -v cp >/dev/null 2>&1 || fail 'required host tool is missing: cp'
  command -v python3 >/dev/null 2>&1 || fail 'python3 is required when --guest-rootfs is used'
fi
if [[ -n $disk_image ]]; then
  command -v stat >/dev/null 2>&1 || fail 'required host tool is missing: stat'
  disk_image="$(realpath -e -- "$disk_image")" || fail "disk image does not exist: $disk_image"
  [[ -f $disk_image ]] || fail "disk image is not a regular file: $disk_image"
  disk_image_bytes="$(stat -c '%s' -- "$disk_image")" || fail "cannot read disk image size: $disk_image"
  [[ $disk_image_bytes =~ ^[0-9]+$ ]] || fail "disk image size is not a decimal byte count: $disk_image"
  ((10#$disk_image_bytes > 0 && 10#$disk_image_bytes % 512 == 0)) ||
    fail "disk image size must be a positive multiple of 512 bytes: $disk_image"
  if [[ -n $bundle_manifest ]] && ((10#$disk_image_bytes > 64 * 1024 * 1024)); then
    fail 'browser bundle disk must fit the 64 MiB limit'
  fi
fi
if ((data_ext4)); then
  command -v dd >/dev/null 2>&1 || fail 'required host tool is missing: dd'
fi
if [[ -n $expected_stdout ]]; then
  expected_stdout="$(realpath -e -- "$expected_stdout")" || fail "expected stdout file does not exist: $expected_stdout"
  [[ -f $expected_stdout ]] || fail "expected stdout path is not a regular file: $expected_stdout"
fi

for tool in "$sdk_root/bin/wasm-linux-dlopen-cc" "$runtime_assets/node" "$runtime_assets/cpio" \
  "$runtime_assets/runner/run-test.js" "$runtime_assets/runner/protocol.js" "$runtime_assets/runner/shutdown.js"; do
  [[ -x $tool || -f $tool ]] || fail "required runtime tool or file is missing: $tool"
done
[[ -x $sdk_root/bin/wasm-linux-dlopen-cc ]] || fail 'SDK compiler is not executable'
[[ -x $runtime_assets/node ]] || fail 'runtime Node executable is not executable'
[[ -x $runtime_assets/cpio ]] || fail 'runtime cpio executable is not executable'
[[ -f $kernel_js ]] || fail "kernel JavaScript module is missing: $kernel_js"
if [[ -n $bundle_manifest ]]; then
  [[ $kernel_js == */dist/index.js ]] || fail 'browser bundle requires --kernel-js to resolve to dist/index.js'
  browser_kernel_dist="${kernel_js%/index.js}"
  browser_kernel_package="${browser_kernel_dist%/dist}"
  browser_vmlinux="$(realpath -e -- "$browser_kernel_package/vmlinux.wasm")" ||
    fail 'browser bundle kernel package is missing vmlinux.wasm'
  browser_bytes=""
  if [[ -e "$browser_kernel_package/node_modules/@wasys-dev/bytes/dist/index.js" ]]; then
    browser_bytes="$(realpath -e -- "$browser_kernel_package/node_modules/@wasys-dev/bytes/dist/index.js")" ||
      fail 'browser bundle kernel package is missing its bytes module'
  else
    browser_bytes="$(realpath -e -- "$browser_kernel_package/node_modules/@wasys-dev/bytes/dist/index.js")" ||
      fail 'browser bundle kernel package is missing its bytes module'
  fi
  for asset in "$kernel_js" "$browser_vmlinux" "$browser_bytes"; do
    [[ -f $asset && -r $asset && -s $asset ]] || fail "browser bundle asset is unreadable or empty: $asset"
  done
fi

fex_binary="$fex_build/Bin/wafex"
[[ -s $fex_binary ]] || fex_binary="$fex_build/Bin/FEX"
fex_server="$fex_build/Bin/wafex-server"
[[ -s $fex_server ]] || fex_server="$fex_build/Bin/FEXServer"

for artifact in \
  "$fex_binary" \
  "$fex_server" \
  "$fex_build/CMakeCache.txt"; do
  [[ -s $artifact ]] || fail "required FEX build artifact is missing: $artifact"
done

# New CMake builds describe the core target's real artifact and type. Older
# builds have no metadata and retain the historical shared-library layout.
runtime_artifact_metadata="$fex_build/wafex-runtime-artifacts.json"
if [[ -e $runtime_artifact_metadata ]]; then
  [[ -s $runtime_artifact_metadata ]] || fail "runtime artifact metadata is empty: $runtime_artifact_metadata"
  read_runtime_metadata_field() {
    "$runtime_assets/node" -e '
      const fs = require("fs");
      let metadata;
      try {
        metadata = JSON.parse(fs.readFileSync(process.argv[1], "utf8"));
      } catch (error) {
        console.error(`invalid runtime artifact metadata: ${error.message}`);
        process.exit(2);
      }
      if (metadata.schemaVersion !== 1) {
        console.error(`unsupported runtime artifact metadata schema: ${metadata.schemaVersion}`);
        process.exit(2);
      }
      const field = process.argv[2];
      if (typeof metadata[field] !== "string" || metadata[field].length === 0) {
        console.error(`runtime artifact metadata field ${field} is missing or invalid`);
        process.exit(2);
      }
      process.stdout.write(metadata[field]);
    ' "$runtime_artifact_metadata" "$1"
  }
  core_type="$(read_runtime_metadata_field coreType)" || fail 'cannot read coreType from wafex-runtime-artifacts.json'
  core_artifact="$(read_runtime_metadata_field coreArtifact)" || fail 'cannot read coreArtifact from wafex-runtime-artifacts.json'
  case "$core_type" in
  STATIC_LIBRARY | SHARED_LIBRARY) ;;
  *) fail "unsupported FEXCore target type in runtime metadata: $core_type" ;;
  esac
  [[ $core_artifact == /* ]] || fail 'coreArtifact in runtime metadata must be an absolute path'
  core_artifact="$(realpath -e -- "$core_artifact")" || fail "coreArtifact from runtime metadata does not exist: $core_artifact"
  [[ -s $core_artifact ]] || fail "coreArtifact from runtime metadata is empty: $core_artifact"
else
  core_type=SHARED_LIBRARY
  core_artifact="$fex_build/FEXCore/Source/libFEXCore.so"
  [[ -s $core_artifact ]] || \
    fail 'runtime artifact metadata is absent and the legacy shared libFEXCore.so is missing; reconfigure this build with the current source CMake files'
fi

cache_file="$fex_build/CMakeCache.txt"
cache_sdk_root="$(sed -n -E 's/^WAFEX_SDK_ROOT:PATH=(.*)$/\1/p' "$cache_file" | head -n 1)"
[[ -n $cache_sdk_root ]] || fail 'FEX build cache is missing WAFEX_SDK_ROOT:PATH'
[[ -d $cache_sdk_root ]] || fail "FEX build SDK root from CMakeCache.txt does not exist: $cache_sdk_root"
cache_sdk_root="$(realpath -e -- "$cache_sdk_root")" || fail 'cannot resolve the SDK root recorded in FEX CMakeCache.txt'
[[ $sdk_root == "$cache_sdk_root" ]] || \
  fail "requested SDK root does not match the SDK used for the FEX build (requested: $sdk_root, build: $cache_sdk_root)"

install_prefix="$(sed -n -E 's/^CMAKE_INSTALL_PREFIX:[^=]*=(.*)$/\1/p' "$cache_file" | head -n 1)"
fex_source="$(sed -n -E 's/^FEX_SOURCE_DIR:[^=]*=(.*)$/\1/p' "$cache_file" | head -n 1)"
[[ $install_prefix == /* ]] || fail 'FEX build has no absolute CMAKE_INSTALL_PREFIX in CMakeCache.txt'
[[ -n $fex_source && -d $fex_source ]] || fail 'FEX source directory from CMakeCache.txt is unavailable'
install_prefix="${install_prefix%/}"

for data_file in \
  "$fex_source/Data/ThunksDB.json" \
  "$fex_source/Data/AppConfig/client.json" \
  "$fex_source/Data/AppConfig/steamwebhelper.json"; do
  [[ -s $data_file ]] || fail "required FEX runtime data is missing: $data_file"
done

if [[ -e $work_dir ]]; then
  [[ -d $work_dir ]] || fail "work directory is not a directory: $work_dir"
  [[ -z $(find "$work_dir" -mindepth 1 -maxdepth 1 -print -quit) ]] || \
    fail "work directory must be empty: $work_dir"
else
  mkdir -p -- "$work_dir"
fi

runner_disk_image="$disk_image"
if ((data_ext4)); then
  # The runtime's first-disk snapshot plugin is read-only. Give the guest a
  # private writable copy instead, and create it with O_EXCL via dd conv=excl
  # so a stale or concurrently-created path cannot be silently overwritten.
  chmod 0700 -- "$work_dir"
  data_ext4_work_image="$work_dir/data-ext4.img"
  (umask 077; dd if="$disk_image" of="$data_ext4_work_image" bs=4M conv=excl status=none) || \
    fail 'cannot create exclusive writable ext4 work image'
  data_ext4_work_bytes="$(stat -c '%s' -- "$data_ext4_work_image")" || \
    fail 'cannot read writable ext4 work image size'
  [[ $data_ext4_work_bytes == "$disk_image_bytes" ]] || \
    fail 'writable ext4 work image size does not match its input image'
  runner_disk_image="$data_ext4_work_image"
fi

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
rootfs_paths_helper="$script_dir/rootfs_paths.py"
if [[ -n $guest_rootfs ]]; then
  [[ -s $rootfs_paths_helper ]] || fail "guest-rootfs path helper is missing: $rootfs_paths_helper"
fi
if ((binfmt_misc)); then
  launcher_source="$script_dir/../test/fixtures/linux-fex-launch.c"
else
  launcher_source="$script_dir/../test/linux-fex-launch.c"
fi
guest_source="$script_dir/../test/fixtures/elf-linux-write-exit-pie.S"
[[ -s $launcher_source ]] || fail "launcher source is missing: $launcher_source"
if [[ -z $guest_elf ]]; then
  [[ -s $guest_source ]] || fail "static PIE fixture source is missing: $guest_source"
else
  guest_header="$(LC_ALL=C "$readelf_tool" -h "$guest_elf")" || fail "cannot read guest ELF header: $guest_elf"
  if grep -Eiq 'Class:[[:space:]]+ELF64' <<<"$guest_header"; then
    grep -Eiq 'Machine:.*(X86-64|x86-64|AArch64|aarch64|RISC-V|riscv)' <<<"$guest_header" || fail 'ELF64 guest must target EM_X86_64, EM_AARCH64, or EM_RISCV'
  elif grep -Eiq 'Class:[[:space:]]+ELF32' <<<"$guest_header"; then
    grep -Eiq 'Machine:.*(Intel 80386|80386|ARM|arm|RISC-V|riscv)' <<<"$guest_header" || fail 'ELF32 guest must target EM_386, EM_ARM, or EM_RISCV'
  else
    fail 'guest ELF must be ELF64 (x86_64/aarch64/riscv64) or ELF32 (i386/arm/riscv32)'
  fi
  grep -Eq 'Type:[[:space:]]+(DYN|EXEC)' <<<"$guest_header" || fail 'guest ELF must be ET_DYN or ET_EXEC'
  guest_program_headers="$(LC_ALL=C "$readelf_tool" -l "$guest_elf")" || fail "cannot read guest ELF program headers: $guest_elf"
  guest_interpreter=""
  if grep -q 'INTERP' <<<"$guest_program_headers"; then
    guest_interpreter="$(sed -n -E 's/.*Requesting program interpreter: ([^]]+)\].*/\1/p' <<<"$guest_program_headers" | head -n 1)"
    [[ -n $guest_interpreter ]] || fail 'cannot parse guest ELF PT_INTERP path'
    [[ $guest_interpreter == /* ]] || fail 'guest ELF PT_INTERP path must be absolute'
    [[ -n $guest_rootfs ]] || fail 'guest ELF must not have PT_INTERP unless --guest-rootfs is provided'
    guest_interpreter_file="$(python3 "$rootfs_paths_helper" resolve --root "$guest_rootfs" \
      --guest-path "$guest_interpreter" --kind file)" || \
      fail "guest ELF interpreter is missing or invalid in --guest-rootfs: $guest_interpreter"
  fi
  guest_dynamic_info="$("$readelf_tool" -d "$guest_elf" 2>/dev/null || true)"
  if grep -q '(NEEDED)' <<<"$guest_dynamic_info" && [[ -z $guest_rootfs ]]; then
    fail 'guest ELF must not require dynamic libraries'
  fi
fi

rootfs="$work_dir/rootfs"
initramfs="$work_dir/initramfs.cpio"
if [[ -n $guest_rootfs ]]; then
  mkdir -- "$rootfs"
  cp -a --no-preserve=ownership -- "$guest_rootfs/." "$rootfs/"
  chmod --reference="$guest_rootfs" "$rootfs"
  rootfs="$(realpath -e -- "$rootfs")"

  ensure_rootfs_directory() {
    local guest_path="$1"
    local final_mode="$2"
    python3 "$rootfs_paths_helper" ensure-dir --root "$rootfs" --guest-path "$guest_path" \
      --mode "$final_mode" >/dev/null || fail "cannot create guest rootfs directory: $guest_path"
  }

  ensure_rootfs_directory /proc 0755
  ensure_rootfs_directory /dev 0755
  ensure_rootfs_directory /tmp 1777
  ensure_rootfs_directory /run 0755
  ensure_rootfs_directory /lib 0755
  ensure_rootfs_directory /usr/lib 0755
  ensure_rootfs_directory "$install_prefix" 0755
  ensure_rootfs_directory "$install_prefix/lib" 0755
  ensure_rootfs_directory "$install_prefix/share/fex-emu/AppConfig" 0755
else
  mkdir -p -- "$rootfs/proc" "$rootfs/dev" "$rootfs/tmp" "$rootfs/run" "$rootfs/lib" "$rootfs/usr/lib"
  chmod 0755 "$rootfs" "$rootfs/proc" "$rootfs/dev" "$rootfs/run" "$rootfs/lib" "$rootfs/usr" "$rootfs/usr/lib"
  chmod 1777 "$rootfs/tmp"
fi

if [[ -n $guest_name ]]; then
  # Reserve a new directory rather than resolving a supplied rootfs link
  # that could alias a different launcher or runtime artifact.
  mkdir -m 0755 -- "$rootfs${guest_path%/*}" ||
    fail 'cannot create private guest program directory'
fi

install_rootfs_file() {
  local guest_path="$1"
  local source_path="$2"
  local mode="$3"
  if [[ -n $guest_rootfs ]]; then
    python3 "$rootfs_paths_helper" install --root "$rootfs" --guest-path "$guest_path" \
      --source "$source_path" --mode "$mode" >/dev/null || fail "cannot install guest rootfs file: $guest_path"
  else
    install -m "$mode" -- "$source_path" "$rootfs$guest_path"
  fi
}

# The private launcher reads NUL-delimited records. Always install the sidecar,
# including an empty one, so a supplied rootfs cannot inject stale test args.
guest_arguments_source="$work_dir/fex-test-arguments"
: >"$guest_arguments_source"
for guest_arg in "${guest_args[@]}"; do
  printf '%s\0' "$guest_arg" >>"$guest_arguments_source"
done
install_rootfs_file /.fex-test-arguments "$guest_arguments_source" 0644

if ((binfmt_misc)); then
  binfmt_marker_source="$work_dir/fex-test-binfmt-marker"
  : >"$binfmt_marker_source"
  install_rootfs_file /.fex-test-binfmt-misc "$binfmt_marker_source" 0644
fi

if ((data_ext4)); then
  data_ext4_marker_source="$work_dir/fex-test-data-ext4-marker"
  : >"$data_ext4_marker_source"
  install_rootfs_file /.fex-test-data-ext4 "$data_ext4_marker_source" 0644
fi

launcher_defines=()
if [[ -n $guest_name ]]; then
  launcher_defines+=("-DFEX_TEST_GUEST_PATH=\"${guest_path}\"")
fi
"$sdk_root/bin/wasm-linux-dlopen-cc" -std=c11 -O2 -Wall -Wextra -Werror -Wcast-qual "${launcher_defines[@]}" \
  "$launcher_source" -o "$work_dir/init"
install_rootfs_file /init "$work_dir/init" 0755

if [[ -n $guest_elf ]]; then
  install_rootfs_file "$guest_path" "$guest_elf" 0755
else
  "$host_cc" -nostdlib -static-pie -Wl,-e,_start "$guest_source" -o "$work_dir/x86-write-exit.elf"
  if ! LC_ALL=C "$readelf_tool" -h "$work_dir/x86-write-exit.elf" | grep -Eq 'Type:[[:space:]]+DYN'; then
    fail 'x86 fixture is not an ET_DYN static PIE'
  fi
  if LC_ALL=C "$readelf_tool" -l "$work_dir/x86-write-exit.elf" | grep -q 'INTERP'; then
    fail 'x86 fixture unexpectedly has PT_INTERP'
  fi
  install_rootfs_file "$guest_path" "$work_dir/x86-write-exit.elf" 0755
fi

# These private test data files are consumed by the prototype init launcher.
if [[ -n $expected_stdout ]]; then
  install_rootfs_file /.fex-test-expected-output "$expected_stdout" 0644
fi
if [[ -n $expected_exit ]]; then
  expected_exit_source="$work_dir/fex-test-expected-exit"
  printf '%s\n' "$expected_exit_value" >"$expected_exit_source"
  install_rootfs_file /.fex-test-expected-exit "$expected_exit_source" 0644
fi

# Keep executables adjacent so FEX can locate its server from its own path.
install_rootfs_file /FEX "$fex_binary" 0755
install_rootfs_file /FEXServer "$fex_server" 0755

# Mirror the build's configured install tree for FEX data and its shared core,
# when FEXCore is a shared target.
if [[ -z $guest_rootfs ]]; then
  mkdir -p -- "$rootfs$install_prefix/lib" "$rootfs$install_prefix/share/fex-emu/AppConfig"
fi
if [[ $core_type == SHARED_LIBRARY ]]; then
  install_rootfs_file "$install_prefix/lib/libFEXCore.so" "$core_artifact" 0644
fi
install_rootfs_file "$install_prefix/share/fex-emu/ThunksDB.json" "$fex_source/Data/ThunksDB.json" 0644
install_rootfs_file "$install_prefix/share/fex-emu/AppConfig/client.json" "$fex_source/Data/AppConfig/client.json" 0644
install_rootfs_file "$install_prefix/share/fex-emu/AppConfig/steamwebhelper.json" "$fex_source/Data/AppConfig/steamwebhelper.json" 0644

(
  cd -- "$rootfs"
  find . -print0 | "$runtime_assets/cpio" --null --create --format=newc --owner=0:0
) >"$initramfs"
[[ -s $initramfs ]] || fail 'assembled initramfs is empty'

if ((prepare_only)); then
  if [[ -n $bundle_manifest ]]; then
    disk_mode=snapshot
    if ((data_ext4)); then
      disk_mode=data-ext4
    fi
    python3 - "$bundle_manifest" "$initramfs" "$browser_vmlinux" "$browser_kernel_dist" "$browser_bytes" \
      "$disk_mode" "$runner_disk_image" <<'PY'
import json
import os
from pathlib import Path
import sys
import tempfile

manifest, archive, vmlinux, kernel_dist, bytes_module, disk_mode, disk_path = sys.argv[1:]
destination = Path(manifest)
payload = {
    "schemaVersion": 1,
    "initramfs": archive,
    "vmlinux": vmlinux,
    "kernelDist": kernel_dist,
    "bytesModule": bytes_module,
    "disk": {"mode": disk_mode, "path": disk_path} if disk_path else None,
}

# Publish only the complete JSON and preserve any concurrent file at the target.
temporary = None
try:
    with tempfile.NamedTemporaryFile("w", dir=destination.parent, encoding="utf-8", delete=False) as stream:
        temporary = Path(stream.name)
        json.dump(payload, stream, indent=2)
        stream.write("\n")
    os.link(temporary, destination)
except OSError as error:
    sys.exit(f"run-linux-fex: cannot write bundle manifest: {error}")
finally:
    if temporary is not None:
        temporary.unlink(missing_ok=True)
PY
  fi
  printf '%s\n' "$initramfs" >&3
  if [[ -n $runner_disk_image ]]; then
    printf '%s\n' "$runner_disk_image" >&3
  fi
  exit 0
fi

printf 'Running FEX Linux/Wasm initramfs with %s CPU(s) and a %s second watchdog.\n' "$cpu_digits" "$timeout_seconds"
runner_command=("$runtime_assets/node" "$runtime_assets/runner/run-test.js" --cpus "$cpus")
if [[ -n $disk_image && $data_ext4 == 0 ]]; then
  runner_command+=(--snapshot-first-disk)
fi
# Only provider-enabled private packages stage this Node entry. Browser
# manifests continue to use index.js and the browser's own provider options.
if [[ $kernel_js == */dist/index.js && -f ${kernel_js%/*}/node-code-arena.js ]]; then
  kernel_js="${kernel_js%/*}/node-code-arena.js"
  [[ ! -L $kernel_js && -s $kernel_js && -r $kernel_js ]] || fail 'invalid private Node kernel entry'
fi
runner_command+=("$kernel_js" "$initramfs")
if [[ -n $disk_image ]]; then
  runner_command+=("$runner_disk_image")
fi
timeout --kill-after=5 "${timeout_seconds}s" "${runner_command[@]}"
