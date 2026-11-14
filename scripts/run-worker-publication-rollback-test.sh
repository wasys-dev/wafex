#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "$script_dir/.." && pwd)"

sdk_root=""
runtime_assets=""
kernel_candidate=""
work_dir=""
timeout_seconds=180
inject_prepare_failure=0
inject_commit_failure=0
fault_patcher=/tmp/luna-worker-publication-rollback/inject_prepare_once.py

usage() {
  cat <<'EOF'
Usage: run-worker-publication-rollback-test.sh \
  --sdk-root PATH --runtime-assets PATH --kernel-candidate PATH --work-dir PATH \
  [--inject-prepare-failure-once | --inject-commit-failure-once] \
  [--fault-patcher PATH] [--timeout-seconds SECONDS]

Build and run a two-Worker publication consumer. By default, the first DSO
publishes normally. Either opt-in fault mode patches only a private candidate
copy and expects that DSO to be rejected before its constructor runs. The
Prepare and Commit fault options are mutually exclusive. All modes then publish
and call a second DSO in both Workers. The supplied candidate is never modified.
EOF
}

fail() {
  printf 'worker-publication-rollback: %s\n' "$1" >&2
  exit 2
}

while (($#)); do
  case "$1" in
  --sdk-root | --runtime-assets | --kernel-candidate | --work-dir | --fault-patcher | --timeout-seconds)
    (($# >= 2)) || { usage >&2; exit 2; }
    option="$1"
    value="$2"
    shift 2
    case "$option" in
    --sdk-root) sdk_root="$value" ;;
    --runtime-assets) runtime_assets="$value" ;;
    --kernel-candidate) kernel_candidate="$value" ;;
    --work-dir) work_dir="$value" ;;
    --fault-patcher) fault_patcher="$value" ;;
    --timeout-seconds) timeout_seconds="$value" ;;
    esac
    ;;
  --inject-prepare-failure-once)
    ((inject_commit_failure == 0)) || fail 'prepare and commit fault modes are mutually exclusive'
    inject_prepare_failure=1
    shift
    ;;
  --inject-commit-failure-once)
    ((inject_prepare_failure == 0)) || fail 'prepare and commit fault modes are mutually exclusive'
    inject_commit_failure=1
    shift
    ;;
  -h | --help)
    usage
    exit 0
    ;;
  *)
    fail "unknown argument: $1"
    ;;
  esac
done

for name in sdk_root runtime_assets kernel_candidate work_dir; do
  [[ -n ${!name} ]] || fail "missing required option --${name//_/-}"
done
[[ $timeout_seconds =~ ^[0-9]+$ ]] || fail 'timeout must be a positive decimal integer'
timeout_seconds="${timeout_seconds#"${timeout_seconds%%[!0]*}"}"
[[ -n $timeout_seconds ]] || fail 'timeout must be greater than zero'
(( ${#timeout_seconds} <= 6 )) || fail 'timeout is too large'
timeout_seconds=$((10#$timeout_seconds))
((timeout_seconds > 0)) || fail 'timeout must be greater than zero'

sdk_root="$(realpath -e -- "$sdk_root")"
runtime_assets="$(realpath -e -- "$runtime_assets")"
kernel_candidate="$(realpath -e -- "$kernel_candidate")"
work_dir="$(realpath -m -- "$work_dir")"
if ((inject_prepare_failure || inject_commit_failure)); then
  fault_patcher="$(realpath -e -- "$fault_patcher")" || fail "fault patcher does not exist: $fault_patcher"
fi
case "$work_dir/" in
/tmp/*) ;;
*) fail "work directory must be under /tmp: $work_dir" ;;
esac
[[ $work_dir != /tmp ]] || fail 'work directory must be a child of /tmp'
[[ ! -e $work_dir ]] || fail "work directory already exists: $work_dir"
[[ -x $sdk_root/bin/wasm-linux-dlopen-cc ]] || fail 'SDK compiler is unavailable'
[[ -x $runtime_assets/node && -x $runtime_assets/cpio ]] || fail 'runtime Node or cpio is unavailable'
[[ -f $runtime_assets/runner/run-test.js ]] || fail 'runtime test runner is unavailable'
[[ -f $kernel_candidate/dist/index.js && -s $kernel_candidate/vmlinux.wasm ]] || fail 'kernel candidate is incomplete'
[[ -f $repo_root/test/fixtures/worker-publication-rollback.c ]] || fail 'rollback consumer source is missing'

consumer_mode_flags=()
if ((inject_prepare_failure || inject_commit_failure)); then
  consumer_mode_flags=(-DWORKER_PUBLICATION_EXPECT_ABORT=1)
fi

mkdir -p -- "$work_dir/rootfs/plugins" "$work_dir/rootfs/proc"
rootfs="$work_dir/rootfs"

"$sdk_root/bin/wasm-linux-dlopen-cc" -O2 -fPIC -Wall -Wextra -Werror -shared \
  "$repo_root/test/fixtures/worker-publication-base.c" -Wl,-soname,libpublication-base.so \
  -o "$rootfs/plugins/libpublication-base.so"
"$sdk_root/bin/wasm-linux-dlopen-cc" -O2 -fPIC -Wall -Wextra -Werror -shared \
  "$repo_root/test/fixtures/worker-publication-fail.c" -Wl,-soname,libpublication-fail.so \
  -o "$rootfs/plugins/libpublication-fail.so"
"$sdk_root/bin/wasm-linux-dlopen-cc" -O2 -fPIC -Wall -Wextra -Werror -shared \
  "$repo_root/test/fixtures/worker-publication-retry.c" -Wl,-soname,libpublication-retry.so \
  -o "$rootfs/plugins/libpublication-retry.so"
"$sdk_root/bin/wasm-linux-dlopen-cc" -O2 -pthread -Wall -Wextra -Werror \
  "${consumer_mode_flags[@]}" \
  "$repo_root/test/fixtures/worker-publication-rollback.c" \
  -Wl,--export=worker_publication_note_ctor -o "$rootfs/init"

kernel_js="$kernel_candidate/dist/index.js"
if ((inject_prepare_failure || inject_commit_failure)); then
  fault_candidate="$work_dir/fault-candidate"
  mkdir -- "$fault_candidate"
  cp -a -- "$kernel_candidate/dist" "$fault_candidate/dist"
  ln -s -- "$kernel_candidate/vmlinux.wasm" "$fault_candidate/vmlinux.wasm"
  ln -s -- "$kernel_candidate/package.json" "$fault_candidate/package.json"
  if [[ -e $kernel_candidate/node_modules ]]; then
    ln -s -- "$kernel_candidate/node_modules" "$fault_candidate/node_modules"
  fi
  printf '%s\n' 'created by explicit isolated fault-injection test mode' > \
    "$fault_candidate/.worker-publication-fault-candidate"
  fault_phase=prepare
  if ((inject_commit_failure)); then
    fault_phase=commit
  fi
  python3 "$fault_patcher" --candidate-dir "$fault_candidate" \
    --publication-path /plugins/libpublication-fail.so --phase "$fault_phase"
  kernel_js="$fault_candidate/dist/index.js"
fi

initramfs="$work_dir/worker-publication-rollback.cpio"
(
  cd -- "$rootfs"
  find . -print0 | "$runtime_assets/cpio" --null --create --format=newc --owner=0:0
) >"$initramfs"

fault_mode=disabled
if ((inject_prepare_failure)); then
  fault_mode=prepare
elif ((inject_commit_failure)); then
  fault_mode=commit
fi
printf 'Running two-Worker publication consumer (fault injection: %s).\n' "$fault_mode"
log_path="$work_dir/runner.log"
set +e
timeout --kill-after=5 "${timeout_seconds}s" "$runtime_assets/node" \
  "$runtime_assets/runner/run-test.js" --cpus 2 "$kernel_js" "$initramfs" \
  >"$log_path" 2>&1
run_status=$?
set -e
cat -- "$log_path"
printf 'two-Worker consumer exit=%d\n' "$run_status"
exit "$run_status"
