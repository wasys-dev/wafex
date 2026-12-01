// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

void EmitContextClear(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CONTEXTCLEAR, "Wasm64 context clear received an unsupported opcode");
  const auto* Op = Context.IR.GetOp<IR::IROp_ContextClear>(CodeNode);

  constexpr uint64_t StateSize = sizeof(FEXCore::Core::CPUState);
  Require(Op->Offset <= StateSize && Op->Size <= StateSize - Op->Offset,
          "Wasm64 context clear range is outside CPUState (offset={}, size={})", Op->Offset, Op->Size);
  Require((Op->Offset % 64) == 0 && (Op->Size % 64) == 0,
          "Wasm64 context clear offset and size must be 64-byte aligned");
  if (Op->Size == 0) {
    return;
  }

  // ContextClear may target values currently held in fixed locals. Commit them
  // before clearing memory, then reload so the cleared values remain visible
  // to subsequent guest instructions.
  EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);

  static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
  constexpr uint64_t StoreBytes = 16;
  const std::array<uint8_t, StoreBytes> Zero {};
  Context.Function.V128Const(Zero);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  for (uint64_t RelativeOffset = 0; RelativeOffset < Op->Size; RelativeOffset += StoreBytes) {
    const uint64_t Offset = static_cast<uint64_t>(Op->Offset) + RelativeOffset;
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.LocalGet(WasmMemoryVectorLocal);
    Require(Context.Function.V128Store(Offset, 4), "Wasm64 could not encode context clear at offset {}", Offset);
  }

  EmitRestoreGuestRegisters(Context.Function, Context.UsedRegisters);
}

} // namespace FEXCore::CPU::Wasm64
