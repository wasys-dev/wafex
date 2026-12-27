#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Opt-in host check compiling and running unittests/TestScalarFpHelpersProd.cpp
# against the real production WafexGuestIR helpers (SSEFloat32.cpp, SSEFMA.cpp,
# SoftFloatUnary.cpp, softfloat_3e with SOFTFLOAT_ROUND_ODD=1, cephes_128bit).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${FEX_BUILD_DIR:-${REPO_ROOT}/build-fex-ir}"

if [[ ! -f "${REPO_ROOT}/External/FEX/CMakeLists.txt" ]]; then
  echo "ERROR: External/FEX submodule missing; initialize submodules first." >&2
  exit 1
fi

if [[ ! -f "${BUILD_DIR}/CMakeCache.txt" ]]; then
  cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DBUILD_FEXCONFIG=OFF \
    -DBUILD_TESTING=OFF \
    -DENABLE_LTO=OFF \
    -DENABLE_X86_HOST_DEBUG=ON \
    -DFEX_BUILD_WASM_IR_PROBE=ON \
    -DWAFEX_STANDALONE=OFF \
    -DWAFEX_BUILD_OPTIN_SCALAR_FP_TEST=ON
else
  cmake -B "${BUILD_DIR}" -DWAFEX_BUILD_OPTIN_SCALAR_FP_TEST=ON
fi

cmake --build "${BUILD_DIR}" -j"$(nproc)" --target TestScalarFpHelpersProd
"${BUILD_DIR}/TestScalarFpHelpersProd"
echo "Z3_W321_OPTIN_SCALAR_FP_SCRIPT_PASS=1"
