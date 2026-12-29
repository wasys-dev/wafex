#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/../.."
lane=${1:?choose cir, spans or scalar}
out=${2:?absolute output directory}
mkdir -p "$out/bin"
tests=test/remote-units
core=Source/Interface/Core
obj=$(mktemp -d)
trap 'rm -f "$obj"/*.o; rmdir "$obj"' EXIT
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
export ASAN_OPTIONS=halt_on_error=1
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
build() {
  local name=$1 src=$2 lang=$CXX std=c++20
  shift 2
  if [[ $src == *.c ]]; then lang=$CC; std=c11; fi
  ccache "$lang" "-std=$std" "${flags[@]}" "$@" -c "$src" -o "$obj/$name.o"
}
check() {
  local name=$1; shift
  "$CXX" -fsanitize=address,undefined -no-pie "$obj/$name.o" "$@" -o "$out/bin/$name"
  "$out/bin/$name" | tee "$out/$name.log"
  grep -q PASS "$out/$name.log"
}
case "$lane" in
  scalar)
    build scalar "$tests/z3_unit.cpp"
    check scalar
    for src in "$tests"/Z3-*.cpp; do
      name=$(basename "$src" .cpp)
      build "$name" "$src"
      check "$name"
    done ;;
  spans)
    cache_flags=(-I"$core/Runtime" -I"$core/Dispatcher" -DWAFEX_EXT_CACHE_CAP=16384u -DWAFEX_EXT_CACHE_TEST_ALLOC_PROBES=1 -DWAFEX_EXT_CACHE_TEST_LOOKUP_PROBES=1)
    build cache-impl "$core/Runtime/ExternalCodeCacheFreestanding.c" "${cache_flags[@]}"
    build cache unittests/TestExternalCodeCacheFreestanding.c "${cache_flags[@]}"
    check cache "$obj/cache-impl.o"
    build cache-hot test/cache-hot-lookup.c "${cache_flags[@]}"
    check cache-hot "$obj/cache-impl.o"
    absent_flags=("${cache_flags[@]}" -DWAFEX_EXT_CACHE_ABSENT_VA_FAST_MISS=1)
    build absent-impl "$core/Runtime/ExternalCodeCacheFreestanding.c" "${absent_flags[@]}"
    build absent test/cache-hot-lookup.c "${absent_flags[@]}"
    check absent "$obj/absent-impl.o"
    build absent-all unittests/TestExternalCodeCacheFreestanding.c "${absent_flags[@]}"
    check absent-all "$obj/absent-impl.o"
    adapter_flags=(-ISource -I"$core/Runtime" -I"$core/Dispatcher" -DWAFEX_EXT_CACHE_CAP=64u)
    build adapter-cache-impl "$core/Runtime/ExternalCodeCacheFreestanding.c" "${adapter_flags[@]}"
    build adapter-impl "$core/Runtime/ExternalCodeCacheAdapter.c" "${adapter_flags[@]}"
    build adapter-sync-inv "$tests/adapter_w403_sync_inv_test.c" "${adapter_flags[@]}"
    check adapter-sync-inv "$obj/adapter-impl.o" "$obj/adapter-cache-impl.o"
    build dual "$tests/dual-stream.cpp" -I"$core/JIT" -ISource
    check dual
    build fill "$tests/test_w372.cpp" -I"$tests/include"
    check fill
    build registers "$tests/test_w374_w380.cpp"
    check registers
    build read-off "$tests/test_w379_w381.cpp" -I"$tests/include"
    check read-off
    build read-on "$tests/test_w379_w381.cpp" -I"$tests/include" -DWAFEX_ENABLE_READ_SPAN_COALESCE
    check read-on ;;
  cir)
    inc=(-I"$core/Dispatcher" -I"$core/Interpreter" -I"$core/Runtime" -I"$tests/cir" -DWAFEX_EXPERIMENTAL_CIR_SIDECAR=1 -Wno-unused-function)
    build rebind "$tests/strict-rebind.c" "${inc[@]}"
    check rebind
    build heat "$tests/eviction-heat.c" "${inc[@]}"
    check heat
    build exec-range "$tests/exec-range.c" "${inc[@]}"
    check exec-range
    build execute "$core/Interpreter/ColdIR2BExecute.c" "${inc[@]}"
    build dispatch "$core/Dispatcher/SnapshotDispatch.c" "${inc[@]}"
    for src in "$tests"/abi10_cir_*.c "$tests"/H3-*.c "$tests"/H3-*.cpp "$tests/w357_w358_check.cpp"; do
      name=$(basename "${src%.*}")
      extra=("$obj/execute.o")
      if [[ $name == abi10* || $name == H3-w36[03]* ]]; then extra+=("$obj/dispatch.o"); fi
      build "$name" "$src" "${inc[@]}"
      check "$name" "${extra[@]}"
    done ;;
  *) exit 2 ;;
esac
echo "PASS lane=$lane compiler=$CC"
