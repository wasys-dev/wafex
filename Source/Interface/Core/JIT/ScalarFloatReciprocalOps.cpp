// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include "FloatReciprocal.h"

#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  bool IsDeadScalarFloatReciprocalResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t ScalarFloatReciprocalDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 scalar reciprocal FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 scalar reciprocal fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 scalar reciprocal result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                                 IR::OrderedNodeWrapper Vector2, bool ReciprocalSquareRoot, bool ZeroUpperBits) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar reciprocal operations support only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 scalar reciprocal operations support only f32 elements (got {} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8);
    (void)ZeroUpperBits; // The 128-bit SSE form retains Vector1's upper three lanes.

    if (IsDeadScalarFloatReciprocalResult(CodeNode, IR::GetName(IROp->Op))) {
      return;
    }

    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      EmitFPRValue(Function, Context.IR, Vector1);
      Function.F32Const(1.0f);
      EmitFPRValue(Function, Context.IR, Vector2);
      Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract native scalar reciprocal input");
      if (ReciprocalSquareRoot) {
        Function.F32Sqrt();
      }
      Function.F32Div();
      Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert native scalar reciprocal result");
      Function.LocalSet(ScalarFloatReciprocalDestinationLocal(CodeNode));
      return;
    }

    // Keep Vector1 on the Wasm stack while the scalar helper reads Vector2.
    // This reads both inputs before the final write, including when post-RA
    // aliases the destination with either source.
    if (IsSameOperand(Vector1, Vector2)) {
      EmitFPRValue(Function, Context.IR, Vector1);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
    } else {
      EmitFPRValue(Function, Context.IR, Vector1);
      EmitFPRValue(Function, Context.IR, Vector2);
    }
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract the scalar reciprocal input bits");
    Function.LocalSet(WasmScratchLocal0);

    // The helper implements the shared SSE approximation and signed-subnormal
    // flush behavior. It leaves the raw input local unchanged and returns raw
    // f32 result bits as i32 so the other Vector1 lanes remain bit-exact.
    EmitF32ReciprocalLane(Function, WasmScratchLocal0, ReciprocalSquareRoot, true);
    Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert the scalar reciprocal result lane");
    Function.LocalSet(ScalarFloatReciprocalDestinationLocal(CodeNode));
  }
} // namespace

void EmitScalarFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFRECPSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFRecpScalarInsert>(CodeNode);
    EmitScalarFloatReciprocal(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, false, Op->ZeroUpperBits);
    return;
  }
  case IR::IROps::OP_VFRSQRTSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFRSqrtScalarInsert>(CodeNode);
    EmitScalarFloatReciprocal(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, true, Op->ZeroUpperBits);
    return;
  }
  default: Require(false, "Wasm64 scalar reciprocal lowering received unsupported opcode {}", static_cast<uint32_t>(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
