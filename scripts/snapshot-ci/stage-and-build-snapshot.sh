#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

usage() {
  cat >&2 <<'USAGE'
Usage:
  stage-and-build-snapshot.sh --repo-root PATH --sdk-build-dir PATH --output-dir PATH
                              [--cache-capacity N] [--cache-l1-capacity N]

Run after the Wasm64 SDK build. The FEX checkout must be clean and pinned to
the revision recorded in External/FEX. The output directory must be empty.
USAGE
}

fail() {
  printf 'snapshot-ci: %s\n' "$*" >&2
  exit 1
}

repo_arg=
sdk_arg=
out_arg=
cache_capacity=65536
cache_l1_capacity=8192

while (($#)); do
  case "$1" in
    --repo-root)
      (($# >= 2)) || { usage; exit 2; }
      repo_arg=$2
      shift 2
      ;;
    --sdk-build-dir)
      (($# >= 2)) || { usage; exit 2; }
      sdk_arg=$2
      shift 2
      ;;
    --output-dir)
      (($# >= 2)) || { usage; exit 2; }
      out_arg=$2
      shift 2
      ;;
    --cache-capacity)
      (($# >= 2)) || { usage; exit 2; }
      cache_capacity=$2
      shift 2
      ;;
    --cache-l1-capacity)
      (($# >= 2)) || { usage; exit 2; }
      cache_l1_capacity=$2
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      usage
      fail "unknown argument: $1"
      ;;
  esac
done

[[ -n $repo_arg && -n $sdk_arg && -n $out_arg ]] || { usage; exit 2; }
[[ -d $repo_arg ]] || fail "repository directory does not exist: $repo_arg"
[[ -d $sdk_arg ]] || fail "SDK build directory does not exist: $sdk_arg"

repo=$(cd -- "$repo_arg" && pwd -P)
sdk=$(cd -- "$sdk_arg" && pwd -P)
mkdir -p -- "$out_arg"
out=$(cd -- "$out_arg" && pwd -P)
fex="$repo/External/FEX"
builder="$repo/scripts/build-snapshot-compiler.py"
patch_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/patches" && pwd -P)"

[[ -d $fex ]] || fail "missing External/FEX checkout"
[[ -f $builder ]] || fail "missing scripts/build-snapshot-compiler.py"
[[ -f $sdk/compile_commands.json ]] || fail "missing SDK compile_commands.json"
[[ -f $sdk/build.ninja ]] || fail "missing SDK build.ninja"
command -v git >/dev/null || fail "git is required"
command -v ninja >/dev/null || fail "ninja is required"
command -v python3 >/dev/null || fail "python3 is required"
command -v patch >/dev/null || fail "patch is required"

expected_fex=287ab6ecd212b27c9e5e93ac515f7fa0f6b5d76d
repo_fex=$(git -C "$repo" ls-tree HEAD External/FEX | awk '$2 == "commit" { print $3 }') || \
  fail "could not read the External/FEX pin from the repository"
[[ $repo_fex == "$expected_fex" ]] || \
  fail "repository records External/FEX at ${repo_fex:-unknown}; expected the pinned Wasm64 SDK revision"
fex_top=$(git -C "$fex" rev-parse --show-toplevel 2>/dev/null) || fail "External/FEX is not initialized"
fex_top=$(cd -- "$fex_top" && pwd -P)
[[ $fex_top == "$fex" ]] || fail "External/FEX is not an initialized submodule worktree"
actual_fex=$(git -C "$fex" rev-parse HEAD 2>/dev/null) || fail "External/FEX is not a Git checkout"
[[ $actual_fex == "$expected_fex" ]] || fail "External/FEX is at $actual_fex; expected the pinned Wasm64 SDK revision"
[[ -z $(git -C "$fex" status --porcelain --untracked-files=normal) ]] || \
  fail "External/FEX must be clean before applying the snapshot overlay"
[[ $out != "$repo" && $out != "$sdk" && $out != "$fex" ]] || \
  fail "output directory must be separate from the repository and SDK build"
case "$out/" in
  "$sdk/"*|"$fex/"*) fail "output directory must not be inside External/FEX or the SDK build" ;;
esac
[[ -z $(find "$out" -mindepth 1 -maxdepth 1 -print -quit) ]] || \
  fail "output directory must be empty"

series="$patch_dir/series.txt"
[[ -f $series ]] || fail "missing ordered patch series"
mapfile -t patches < <(sed '/^[[:space:]]*$/d' "$series")
((${#patches[@]} == 20)) || fail "expected 20 ordered FEX patches"
for name in "${patches[@]}"; do
  [[ $name != */* && -f $patch_dir/$name ]] || fail "invalid or missing patch in series: $name"
done

tmp=$(mktemp -d "$out/.snapshot-ci.XXXXXX")
cleanup() {
  rm -rf -- "$tmp"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

preflight="$tmp/fex-preflight"
mkdir -p "$preflight"
fex_paths=(
  FEXCore/Source/Interface/Core/Frontends/Arm64/OpcodeDispatcher.cpp
  FEXCore/Source/Interface/IR/Passes/RegisterAllocationPass.cpp
  FEXCore/Source/Interface/Core/OpcodeDispatcher/Vector.cpp
  FEXCore/Source/Interface/Core/OpcodeDispatcher/AVX_128.cpp
  FEXCore/Source/Interface/IR/Passes/RedundantFlagCalculationElimination.cpp
)
for rel in "${fex_paths[@]}"; do
  [[ -f $fex/$rel ]] || fail "pinned FEX source is missing $rel"
  mkdir -p "$preflight/$(dirname -- "$rel")"
  cp -- "$fex/$rel" "$preflight/$rel"
done

printf 'snapshot-ci: checking ordered FEX overlays\n'
for name in "${patches[@]}"; do
  patch --batch --silent --fuzz=0 -p1 -d "$preflight" < "$patch_dir/$name" || \
    fail "overlay preflight failed at $name"
done

printf 'snapshot-ci: applying FEX overlays to %s\n' "$fex"
for name in "${patches[@]}"; do
  patch --batch --silent --fuzz=0 -p1 -d "$fex" < "$patch_dir/$name" || \
    fail "overlay application failed at $name"
done

shadow="$tmp/sdk-build-view"
mkdir -p "$shadow"
while IFS= read -r -d '' entry; do
  base=${entry##*/}
  [[ $base == compile_commands.json ]] && continue
  ln -s -- "$entry" "$shadow/$base"
done < <(find "$sdk" -mindepth 1 -maxdepth 1 -print0)

python3 - "$sdk/compile_commands.json" "$shadow/compile_commands.json" "$tmp/compiler-wrappers" <<'PY'
import json
import os
from pathlib import Path
import shutil
import shlex
import sys

source, destination, wrappers = map(Path, sys.argv[1:])
rows = json.loads(source.read_text(encoding="utf-8"))
if not isinstance(rows, list) or not rows:
    raise SystemExit("snapshot-ci: compile_commands.json is empty or malformed")

wrappers.mkdir(parents=True, exist_ok=True)
wrapper_map = {}
wrapped = 0
for row in rows:
    command = row.get("command")
    if command is None and isinstance(row.get("arguments"), list):
        command = shlex.join(row["arguments"])
    if not isinstance(command, str):
        raise SystemExit("snapshot-ci: compile database entry lacks a command")
    argv = shlex.split(command)
    if not argv:
        raise SystemExit("snapshot-ci: compile database contains an empty command")
    if Path(argv[0]).name == "env":
        raise SystemExit("snapshot-ci: env-wrapped compiler launchers are unsupported")
    # CMake often omits the Ninja compiler launcher from compile_commands.
    # The stand-alone snapshot build replays these commands outside Ninja.
    if os.environ.get("WAFEX_SNAPSHOT_CCACHE") == "1" and Path(argv[0]).name not in {"ccache", "sccache"}:
        argv.insert(0, "ccache")
    if Path(argv[0]).name in {"ccache", "sccache"}:
        launcher = shutil.which(argv[0])
        if launcher is None:
            raise SystemExit(f"snapshot-ci: compiler launcher is unavailable: {argv[0]}")
        if len(argv) < 2 or argv[1].startswith("-"):
            raise SystemExit("snapshot-ci: launcher-specific options are unsupported")
        compiler = argv[1]
        key = (launcher, compiler)
        wrapper = wrapper_map.get(key)
        if wrapper is None:
            wrapper = wrappers / f"compiler-{len(wrapper_map) + 1}"
            invocation = shlex.join([launcher, compiler])
            wrapper.write_text("#!/usr/bin/env bash\nexec " + invocation + ' "$@"\n', encoding="utf-8")
            wrapper.chmod(0o755)
            wrapper_map[key] = wrapper
        argv[0] = str(wrapper)
        del argv[1]
        wrapped += 1
    row["command"] = shlex.join(argv)
    row.pop("arguments", None)

destination.write_text(json.dumps(rows, separators=(",", ":")) + "\n", encoding="utf-8")
print(f"snapshot-ci: normalized SDK compile database ({wrapped} ccache/sccache command(s) preserved via compiler shims)")
PY

commands="$tmp/ninja-commands.txt"
link="$tmp/fex-offline-compiler.link"
ninja -C "$sdk" -t commands Bin/FEXOfflineCompiler > "$commands" || \
  fail "could not query the SDK link command"
[[ -s $commands ]] || fail "Ninja returned no commands for Bin/FEXOfflineCompiler"
tail -n 1 "$commands" > "$link"
[[ -s $link ]] || fail "Ninja returned an empty compiler link command"

printf 'snapshot-ci: building snapshot compiler\n'
python3 "$builder" \
  --memory-provider external \
  --compiler-allocator libc \
  --include-softfloat \
  --cache-capacity "$cache_capacity" \
  --cache-l1-capacity "$cache_l1_capacity" \
  --link "$link" \
  "$shadow" \
  "$out"
