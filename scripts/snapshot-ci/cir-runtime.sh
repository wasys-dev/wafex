#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Keep this development-only overlay out of the normal runtime archive.
set -euo pipefail
dest=${1:?new output directory}
core=Source/Interface/Core
cc=${WAFEX_FREESTANDING_CC:-clang-22}
mkdir -p "$dest"/{Dispatcher,Interpreter,Runtime}
cir_cap=${WAFEX_CIR_SIDECAR_CAP:-16384}
flags=(--target=wasm64-unknown-unknown -O2 -mbulk-memory -ffreestanding
       -Wall -Wextra -Werror -DWAFEX_EXPERIMENTAL_CIR_SIDECAR=1
       "-DWAFEX_CIR_SIDECAR_CAP=${cir_cap}u"
       -ISource -I"$core/Runtime" -I"$core/Dispatcher")
"$cc" "${flags[@]}" -c "$core/Dispatcher/SnapshotDispatch.c" -o "$dest/dispatch.o"
"$cc" "${flags[@]}" -c "$core/Interpreter/ColdIR2BExecute.c" -o "$dest/cold.o"
"$cc" "${flags[@]}" -DWAFEX_EXTERNAL_FREESTANDING=1 \
  -DWAFEX_EXT_CACHE_CAPACITY=65536 -DWAFEX_EXT_CACHE_L1_CAPACITY=8192 \
  -DWAFEX_EXT_CACHE_L1_WAYS=2 -DWAFEX_EXT_CACHE_CHAIN_CAP=64 \
  -c "$core/Runtime/ExternalCodeCacheAdapter.c" -o "$dest/codecache_adapter.o"
cp "$core/Dispatcher/WafexCirSidecar.h" "$dest/Dispatcher/"
cp "$core/Interpreter/ColdIR2BExecute.h" "$dest/Interpreter/"
cp "$core/Runtime/SnapshotFrame.h" "$dest/Runtime/"
cp runtime/snapshot-compiler.mjs "$dest/"
echo "$cir_cap" > "$dest/sidecar_cap.txt"
git rev-parse HEAD > "$dest/revision.txt"
