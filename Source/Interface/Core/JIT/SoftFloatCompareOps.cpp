// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SoftFloatCompare.h"

#include <FEXCore/Core/CoreState.h>

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t GPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 F80Cmp result "
                                                                                                                 "must use an allocated or "
                                                                                                                 "fixed GPR local");
    return LocalForRegister(Destination);
  }

} // namespace

void EmitSoftFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_F80CMP, "Wasm64 soft-float compare received opcode {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 F80Cmp must produce the i32 FCMP flag bitset");
  Require(Context.SystemImports != nullptr, "Wasm64 F80Cmp lowering has no system imports");
  Require(Context.SystemImports->SoftFloatCompare.has_value(), "Wasm64 F80Cmp lowering has no soft-float compare import");

  const auto* Op = Context.IR.GetOp<IR::IROp_F80Cmp>(CodeNode);

  const uint32_t Import = *Context.SystemImports->SoftFloatCompare;
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Op->Quiet));
  EmitFPRValue(Context.Function, Context.IR, Op->X80Src1);
  EmitFPRValue(Context.Function, Context.IR, Op->X80Src2);
  if (!Context.EmitFastMemCall(WasmFastMemKind::F80Cmp, Import)) {
    Context.CallImport(Import);
  }

  // OP_F80CMP returns FCMP_FLAG_LT/EQ/UNORDERED in bits 0..2.
  Context.Function.I64Const(0x7);
  Context.Function.I64And();
  Context.Function.LocalSet(GPRDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
