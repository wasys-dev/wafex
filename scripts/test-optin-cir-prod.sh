#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Isolated opt-in production CIR3 export + execute + sidecar + dispatch/exit runner.
# Leaves default builds (WAFEX_EXPERIMENTAL_CIR_SIDECAR=0) and .github/workflows/ untouched.
#
# Required inputs for hosted runs:
#   - External/FEX initialized (exact list in .github/workflows/ci.yml lines 146-160)
#   - build-fex-ir configured & built via ci.yml lines 194-204 (or pass FEX_BUILD_DIR)
set -euo pipefail
cd "$(dirname "$0")/.."

OUT_DIR=${1:-"${PWD}/build-optin-cir-prod"}
FEX_BUILD_DIR=${FEX_BUILD_DIR:-build-fex-ir}
FEX_DIR=${FEX_DIR:-External/FEX}
CC_BIN=${CC:-clang}
CXX_BIN=${CXX:-clang++}
mkdir -p "$OUT_DIR"

echo "[1/3] Verify default-OFF SnapshotDispatch.c (unset and =0)..."
CORE=Source/Interface/Core
"$CC_BIN" -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function \
  -I"$CORE/Dispatcher" -I"$CORE/Runtime" -ISource \
  -c "$CORE/Dispatcher/SnapshotDispatch.c" -o "$OUT_DIR/dispatch_default_off.o"
"$CC_BIN" -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function \
  -DWAFEX_EXPERIMENTAL_CIR_SIDECAR=0 \
  -I"$CORE/Dispatcher" -I"$CORE/Runtime" -ISource \
  -c "$CORE/Dispatcher/SnapshotDispatch.c" -o "$OUT_DIR/dispatch_explicit_off.o"

echo "[2/3] Check hosted FEXCore build inputs..."
if [[ ! -d "$FEX_BUILD_DIR" || ! -d "$FEX_DIR/FEXCore/include" ]]; then
  echo "ERROR: Missing $FEX_BUILD_DIR or $FEX_DIR/FEXCore/include." >&2
  echo "Run the ci.yml build-fex-ir setup first (clang/clang++, Ninja, WAFEX_STANDALONE=OFF, FEX_BUILD_WASM_IR_PROBE=ON)." >&2
  exit 2
fi

echo "[3/3] Compile & link REAL production ColdIR2BExport.cpp + ColdIR2BExecute.c + SnapshotDispatch.c (ON)..."
COMMON_FLAGS=(-O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
FEX_INCS=(
  -I"$FEX_DIR/Source"
  -I"$FEX_DIR/Source/Tools/CommonTools"
  -I"$FEX_DIR/FEXCore/Source"
  -I"$FEX_DIR/FEXCore/include"
  -I"$FEX_DIR/External/fmt/include"
  -I"$FEX_DIR/External/xxhash"
  -I"$FEX_DIR/External/range-v3/include"
  -I"$FEX_DIR/External/unordered_dense/include"
  -I"$FEX_DIR/External/vixl/src"
  -I"$FEX_BUILD_DIR/include"
  -I"$FEX_DIR/CodeEmitter"
  -ISource
  -ICodeEmitter/include
  -I"$CORE/Dispatcher"
  -I"$CORE/Interpreter"
  -I"$CORE/Runtime"
)
DEFS=(-DWAFEX_EXPERIMENTAL_CIR_SIDECAR=1 -DWAFEX_ENABLE_COLD_IR3=1 -DARCHITECTURE_x86_64=1 -DJIT_ARM64)

"$CC_BIN" -std=c11 "${COMMON_FLAGS[@]}" "${DEFS[@]}" \
  -I"$CORE/Interpreter" -I"$CORE/Runtime" \
  -c "$CORE/Interpreter/ColdIR2BExecute.c" -o "$OUT_DIR/ColdIR2BExecute.o"
"$CC_BIN" -std=c11 "${COMMON_FLAGS[@]}" "${DEFS[@]}" \
  -I"$CORE/Dispatcher" -I"$CORE/Runtime" -ISource \
  -c "$CORE/Dispatcher/SnapshotDispatch.c" -o "$OUT_DIR/SnapshotDispatch.o"
"$CXX_BIN" -std=c++20 "${COMMON_FLAGS[@]}" "${DEFS[@]}" "${FEX_INCS[@]}" \
  -c "$CORE/Interpreter/ColdIR2BExport.cpp" -o "$OUT_DIR/ColdIR2BExport.o"
"$CXX_BIN" -std=c++20 "${COMMON_FLAGS[@]}" "${DEFS[@]}" "${FEX_INCS[@]}" \
  -c test/optin-cir/test_prod_cir_export_dispatch_exit.cpp -o "$OUT_DIR/test_prod_cir.o"

find_lib() {
  local name=$1
  find "$FEX_BUILD_DIR" -name "lib${name}.a" | head -n 1
}
LIBS=()
for lib in WafexGuestIR FEXCore FEXCore_Base Common JemallocDummy CodeEmitter; do
  found=$(find_lib "$lib")
  if [[ -z "$found" ]]; then
    echo "ERROR: Required archive lib${lib}.a not found under $FEX_BUILD_DIR" >&2
    exit 2
  fi
  LIBS+=("$found")
done
# Pick up optional transitive archives emitted by CMake under build-fex-ir.
for lib in fmt xxhash vixl FEXCore_Config tracy zydis Zycore cpptrace cephes_128bit; do
  found=$(find_lib "$lib" || true)
  if [[ -n "$found" ]]; then
    LIBS+=("$found")
  fi
done
echo "Linking ${#LIBS[@]} archives from $FEX_BUILD_DIR"

"$CXX_BIN" -fsanitize=address,undefined -no-pie \
  "$OUT_DIR/test_prod_cir.o" \
  "$OUT_DIR/ColdIR2BExport.o" \
  "$OUT_DIR/ColdIR2BExecute.o" \
  "$OUT_DIR/SnapshotDispatch.o" \
  -Wl,--start-group "${LIBS[@]}" -Wl,--end-group \
  -lpthread -ldl -lrt -lm -o "$OUT_DIR/test_prod_cir_export_dispatch_exit"

export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
export ASAN_OPTIONS=halt_on_error=1
"$OUT_DIR/test_prod_cir_export_dispatch_exit" | tee "$OUT_DIR/run.log"
grep -q "PASS \[H3_W373_OPTIN_PROD_CIR_E2E\]" "$OUT_DIR/run.log"
echo "H3_W373_OPTIN_PROD_CIR_SCRIPT_PASS=1"
