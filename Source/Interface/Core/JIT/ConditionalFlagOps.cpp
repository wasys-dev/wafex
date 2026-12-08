// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ArithmeticFlags.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitMaskedOperand(LoweringContext& Context, IR::OrderedNodeWrapper Src, uint32_t Width, uint32_t DestLocal) {
    EmitValue(Context.Function, Context.IR, Src, Context.GuestEntry);
    if (Width < 64) {
      Context.Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
      Context.Function.I64And();
    }
    Context.Function.LocalSet(DestLocal);
  }
} // namespace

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

  // Snapshot operands before computing flags. These temporaries are
  // independent of the post-RA source locals, including when Src1 == Src2.
  EmitMaskedOperand(Context, Src1, Width, WasmScratchLocal0);
  uint32_t RightLocal = WasmScratchLocal0;
  if (!IsSameOperand(Src1, Src2)) {
    RightLocal = WasmScratchLocal1;
    EmitMaskedOperand(Context, Src2, Width, RightLocal);
  }

  EmitAddSubNZCV(Context.Function, Width, Subtract, WasmScratchLocal0, RightLocal, WasmArithmeticResultLocal);
  Context.Function.I32WrapI64();
  Context.Function.LocalSet(WasmNZCVLocal);

  Context.Function.Else();
  Context.Function.I32Const(static_cast<int32_t>(static_cast<uint32_t>(FalseNZCV & 0xF) << 28));
  Context.Function.LocalSet(WasmNZCVLocal);
  Context.Function.End();
}
} // namespace FEXCore::CPU::Wasm64
