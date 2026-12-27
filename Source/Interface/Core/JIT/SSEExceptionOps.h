// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace CodeEmitter {
class FunctionEmitter;
}

namespace FEXCore::CPU::Wasm64 {
struct LoweringContext;

void EmitSSEConversionExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
void EmitSSEConversionStatusAndExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
void EmitSSEArithmeticExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal);
void EmitSSEStoredFaultExitIf(LoweringContext& Context);
void EmitSSECheckAndStoreFault(CodeEmitter::FunctionEmitter& Fn, uint32_t State, uint32_t FlagsLocal,
                               uint32_t MxcsrTmp, uint32_t UnmaskedTmp, uint32_t PendingTmp,
                               uint32_t FaultRecTmp, bool InvalidateFPControl);
} // namespace FEXCore::CPU::Wasm64
