// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

void EmitConditionalFlags(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CONDADDNZCV || IROp->Op == IR::IROps::OP_CONDSUBNZCV,
          "Wasm64 conditional flag lowering received unsupported IR op {}", IR::GetName(IROp->Op));

  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
  const bool Subtract = IROp->Op == IR::IROps::OP_CONDSUBNZCV;
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  IR::CondClass Condition;
  uint8_t FalseNZCV;
  if (Subtract) {
    const auto* Op = Context.IR.GetOp<IR::IROp_CondSubNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    Condition = Op->Cond;
    FalseNZCV = Op->FalseNZCV;
  } else {
    const auto* Op = Context.IR.GetOp<IR::IROp_CondAddNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    Condition = Op->Cond;
    FalseNZCV = Op->FalseNZCV;
  }

  // Consume the old packed flags before either branch writes the new state.
  EmitNZCVCondition(Context.Function, Condition);
  Context.Function.If();

  Context.EmitAddSubFlags(Src1, Src2, Width, Subtract);

  Context.Function.Else();
  Context.Function.I32Const(static_cast<int32_t>(static_cast<uint32_t>(FalseNZCV & 0xF) << 28));
  Context.Function.LocalSet(WasmNZCVLocal);
  Context.Function.End();
}
} // namespace FEXCore::CPU::Wasm64
