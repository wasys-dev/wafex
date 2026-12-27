#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Opt-in hosted check compiling real production Source/Interface/Core/JIT/MemoryOps.cpp
# and Source/Interface/Core/JIT/ReadSpanCoalesce.h with WAFEX_ENABLE_READ_SPAN_COALESCE=0
# and =1, verifying both ON vs OFF observable emission difference and fault/permission safety.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_ROOT="${1:-${ROOT_DIR}/build-optin-readspan}"
OFF_DIR="${BUILD_ROOT}/off"
ON_DIR="${BUILD_ROOT}/on"
CC_BIN="${CC:-clang}"
CXX_BIN="${CXX:-clang++}"

build_and_run() {
  local dir="$1"
  local flag="$2"
  local log="$3"
  cmake -S "${ROOT_DIR}" -B "${dir}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="${CC_BIN}" \
    -DCMAKE_CXX_COMPILER="${CXX_BIN}" \
    -DCMAKE_CXX_FLAGS="-DWAFEX_ENABLE_READ_SPAN_COALESCE=${flag}" \
    -DBUILD_FEXCONFIG=OFF \
    -DBUILD_TESTING=OFF \
    -DENABLE_LTO=OFF \
    -DENABLE_X86_HOST_DEBUG=ON \
    -DFEX_BUILD_WASM_IR_PROBE=ON \
    -DWAFEX_STANDALONE=OFF \
    -DWAFEX_BUILD_OPTIN_READSPAN_TEST=ON
  cmake --build "${dir}" -j"$(nproc)" --target TestReadSpanCoalesceProd
  "${dir}/TestReadSpanCoalesceProd" | tee "${log}"
}

mkdir -p "${BUILD_ROOT}"
build_and_run "${OFF_DIR}" 0 "${BUILD_ROOT}/off.log"
build_and_run "${ON_DIR}" 1 "${BUILD_ROOT}/on.log"

grep -q "PASS \[TestReadSpanCoalesceProd\] mode=OFF" "${BUILD_ROOT}/off.log"
grep -q "PASS \[TestReadSpanCoalesceProd\] mode=ON" "${BUILD_ROOT}/on.log"
grep -q "probe_read_calls=1 invalidated=0" "${BUILD_ROOT}/off.log"
grep -q "probe_read_calls=0 invalidated=1" "${BUILD_ROOT}/on.log"

OFF_BYTES="$(sed -n 's/.*body_bytes=\([0-9]*\).*/\1/p' "${BUILD_ROOT}/off.log")"
ON_BYTES="$(sed -n 's/.*body_bytes=\([0-9]*\).*/\1/p' "${BUILD_ROOT}/on.log")"
if [[ -z "${OFF_BYTES}" || -z "${ON_BYTES}" || "${OFF_BYTES}" == "${ON_BYTES}" ]]; then
  echo "FAIL: expected distinct emitted body size between OFF (${OFF_BYTES}) and ON (${ON_BYTES})" >&2
  exit 1
fi
echo "PASS [optin-read-span-coalesce] off_bytes=${OFF_BYTES} on_bytes=${ON_BYTES} probe_read_calls=1->0 invalidated=0->1"
