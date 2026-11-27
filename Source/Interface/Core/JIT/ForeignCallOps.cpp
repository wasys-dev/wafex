// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
void EmitBeginForeignCall(CodeEmitter::FunctionEmitter& Function) {
  constexpr uint32_t SignalRestoreGenerationOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmSignalRestoreGeneration);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load(SignalRestoreGenerationOffset), "Wasm64 could not snapshot signal-restore generation before foreign call");
  Function.LocalSet(WasmForeignGenerationLocal);
}

void EmitPublishGuestRIP(CodeEmitter::FunctionEmitter& Function) {
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmActiveGuestRIPLocal);
  Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip)), "Wasm64 could not publish the active guest RIP before a "
                                                                                "foreign call");
}

void EmitFinishPureForeignCall(CodeEmitter::FunctionEmitter& Function) {
  constexpr uint32_t SignalRestoreGenerationOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmSignalRestoreGeneration);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load(SignalRestoreGenerationOffset), "Wasm64 could not reload signal-restore generation after foreign call");
  Function.LocalGet(WasmForeignGenerationLocal);
  Function.I64Ne();
  Function.If();
  Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Function.Return();
  Function.End();
}

void EmitFinishForeignCall(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask) {
  EmitFinishPureForeignCall(Function);
  EmitRestoreGuestRegisters(Function, Mask);
}
} // namespace FEXCore::CPU::Wasm64
