// SPDX-License-Identifier: MIT
#pragma once

namespace FEXCore::CPU::Wasm64 {
struct LoweringContext;

// Emit the architectural TF check for a guest instruction entrypoint.
// The caller must have initialized guest register locals and set
// WasmActiveGuestRIPLocal to the entrypoint's guest RIP first.
void EmitSingleStepEntryCheck(LoweringContext& Context);
} // namespace FEXCore::CPU::Wasm64
