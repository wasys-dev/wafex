#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
DEFAULT_TARGET_DIR="/symlink-mnt/s/VirtualHuman2026/repos/web86/FEX-exp/.swarm-tmp/x87-fwait/naga-target"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-${DEFAULT_TARGET_DIR}}"

cargo build \
  --manifest-path "${SCRIPT_DIR}/Cargo.toml" \
  --release \
  --target wasm32-unknown-unknown

OUT_WASM="${1:-${CARGO_TARGET_DIR}/wasm32-unknown-unknown/release/naga_spv_wgsl.wasm}"
if [[ "${OUT_WASM}" != "${CARGO_TARGET_DIR}/wasm32-unknown-unknown/release/naga_spv_wgsl.wasm" ]]; then
  mkdir -p "$(dirname -- "${OUT_WASM}")"
  cp "${CARGO_TARGET_DIR}/wasm32-unknown-unknown/release/naga_spv_wgsl.wasm" "${OUT_WASM}"
fi
ls -lh "${OUT_WASM}"
