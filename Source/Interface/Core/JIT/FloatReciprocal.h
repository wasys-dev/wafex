// SPDX-License-Identifier: MIT
#pragma once

#include "CodeEmitter/Emitter.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

// Reads the low 32 bits of InputBitsLocal as an IEEE-754 f32 bit pattern,
// preserves that input local, and leaves the raw f32 result bits as i32 on the
// Wasm operand stack. InputBitsLocal must not be WasmScratchLocal1: that i64
// local is reserved for the helper's temporary. No other local is modified.
// The caller owns the input local and may use other scratch locals to retain
// results. When FlushSubnormalInputAndOutput is true, subnormal inputs are
// treated as signed zero and subnormal outputs are flushed to signed zero.
void EmitF32ReciprocalLane(CodeEmitter::FunctionEmitter& Function, uint32_t InputBitsLocal,
                           bool ReciprocalSquareRoot, bool FlushSubnormalInputAndOutput);

} // namespace FEXCore::CPU::Wasm64
