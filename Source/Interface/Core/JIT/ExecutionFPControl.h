// SPDX-License-Identifier: MIT
#pragma once

#include "IRCompiler.h"
#include "Interface/Core/Helpers/FPControl.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
// Clobbers WasmScratchLocal2 and leaves the zero-extended full execution
// control word on the operand stack. Guest MXCSR is read only for first-use
// initialization.
inline void EmitGetExecutionFPControl(CodeEmitter::FunctionEmitter& Function) {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t FPControlOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmFPControl);

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(FPControlOffset), "Wasm64 could not read private execution FP control");
  Function.LocalSet(WasmScratchLocal2);

  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(FPControlValid);
  Function.I64And();
  Function.I64Eqz();
  Function.If();
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not initialize execution FP control from MXCSR");
  Function.I64Const(13);
  Function.I64ShrU();
  Function.I64Const(FPControlRoundingMask);
  Function.I64And();
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not initialize execution FP control from MXCSR");
  Function.I64Const(3);
  Function.I64ShrU();
  Function.I64Const(FPControlDAZ);
  Function.I64And();
  Function.I64Or();
  Function.I64Const(FPControlValid);
  Function.I64Or();
  Function.LocalSet(WasmScratchLocal2);

  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal2);
  Require(Function.I64Store32(FPControlOffset), "Wasm64 could not initialize private execution FP control");
  Function.End();
  Function.LocalGet(WasmScratchLocal2);
}
} // namespace FEXCore::CPU::Wasm64
