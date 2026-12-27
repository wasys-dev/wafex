#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Opt-in hosted check compiling real production Source/Interface/Core/JIT/ScalarLoopOps.cpp
# and Source/Interface/Core/JIT/VectorFillBurst.h via WAFEX_BUILD_OPTIN_VECFILL_TEST=ON.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${1:-${ROOT_DIR}/build-optin-vecfill}"
LOG_FILE="${BUILD_DIR}/TestVectorFillBurstProd.log"
CC_BIN="${CC:-clang}"
CXX_BIN="${CXX:-clang++}"

mkdir -p "${BUILD_DIR}"
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="${CC_BIN}" \
  -DCMAKE_CXX_COMPILER="${CXX_BIN}" \
  -DBUILD_FEXCONFIG=OFF \
  -DBUILD_TESTING=OFF \
  -DENABLE_LTO=OFF \
  -DENABLE_X86_HOST_DEBUG=ON \
  -DFEX_BUILD_WASM_IR_PROBE=ON \
  -DWAFEX_STANDALONE=OFF \
  -DWAFEX_BUILD_OPTIN_VECFILL_TEST=ON
cmake --build "${BUILD_DIR}" -j"$(nproc)" --target TestVectorFillBurstProd
"${BUILD_DIR}/TestVectorFillBurstProd" | tee "${LOG_FILE}"
grep -q "PASS \[TestVectorFillBurstProd\]" "${LOG_FILE}"
echo "PASS [optin-vector-fill-prod] build_dir=${BUILD_DIR}"
