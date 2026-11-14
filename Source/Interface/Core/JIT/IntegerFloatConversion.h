// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace CodeEmitter {
class FunctionEmitter;
}

namespace FEXCore::CPU::Wasm64 {
// InputLocal is a signed, sign-extended i32 in an i64 local. ModeLocal holds
// MXCSR.RC (0=nearest, 1=down, 2=up, 3=toward zero). OutputLocal receives the
// zero-extended f32 bits. The helper preserves InputLocal and ModeLocal and
// sets sticky MXCSR.PE when the conversion is inexact.
void EmitSignedI32ToF32Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal);

// InputLocal holds a signed i64. OutputLocal receives the f64 bits; the source
// and mode locals are preserved, ScratchLocal2 is clobbered with |input|. When
// UpdateMXCSR is true (the default), sticky MXCSR.PE is set when inexact.
void EmitSignedI64ToF64Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal,
                            bool UpdateMXCSR = true);

// Same input/mode/output contract as EmitSignedI64ToF64Bits, but outputs
// zero-extended f32 bits. ScratchLocal2 is clobbered with |input|.
void EmitSignedI64ToF32Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal);

// Writes the newly raised MXCSR.PE bit (or zero) for an integer-to-float
// conversion, determined from the rounded result rather than sticky MXCSR.
// InputLocal is a signed i64 (i32 inputs must be sign-extended), ResultLocal
// contains the zero-extended f32/f64 result bits, and OutputLocal is clobbered.
// The input and result locals are preserved.
void EmitIntegerToFloatPrecisionFlag(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ResultLocal,
                                     uint32_t DestinationElementBytes, uint32_t OutputLocal);
} // namespace FEXCore::CPU::Wasm64
