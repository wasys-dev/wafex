// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU {
// Polls the Linux-on-Wasm user execution boundary. Only the Wasm dispatcher
// calls this after guest state has been materialized.
[[nodiscard]] int32_t FEXWasmUserPoll();
} // namespace FEXCore::CPU
