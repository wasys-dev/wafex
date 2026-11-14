// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
struct LoweringContext;

void EmitSSEConversionExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
void EmitSSEConversionStatusAndExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
void EmitSSEArithmeticExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
} // namespace FEXCore::CPU::Wasm64
