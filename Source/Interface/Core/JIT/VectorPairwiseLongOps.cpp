// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low32Mask {
    0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0,
    0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0,
  };

  uint32_t PairwiseLongDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 pairwise-long "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  template<typename OpType, bool Accumulate>
  void EmitPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} currently supports only 128-bit vectors", Operation);

    const uint32_t ResultWidth = IR::OpSizeAsBits(IROp->ElementSize);
    Require(ResultWidth == 16 || ResultWidth == 32 || ResultWidth == 64,
            "Wasm64 {} supports only 8-to-16, 16-to-32, or 32-to-64-bit pairwise long", Operation);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t DestinationLocal = PairwiseLongDestinationLocal(CodeNode);

    if (ResultWidth == 16 || ResultWidth == 32) {
      EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
      if (ResultWidth == 16) {
        Context.Function.I16x8ExtaddPairwiseI8x16S();
      } else {
        Context.Function.I32x4ExtaddPairwiseI16x8S();
      }
      if constexpr (Accumulate) {
        EmitVectorValue(Context.Function, Context.IR, Op->Acc, Context.GuestEntry);
        if (ResultWidth == 16) {
          Context.Function.I16x8Add();
        } else {
          Context.Function.I32x4Add();
        }
      }
      Context.Function.LocalSet(DestinationLocal);
      return;
    }

    // For 32-to-64, each i64 lane holds two adjacent i32 values. Shift the
    // low half up and arithmetic-shift it back to sign-extend it; a separate
    // arithmetic shift extracts the high half. Add both vectors in parallel.
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    Context.Function.I32Const(32);
    Context.Function.I64x2Shl();
    Context.Function.I32Const(32);
    Context.Function.I64x2ShrS();
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    Context.Function.I32Const(32);
    Context.Function.I64x2ShrS();
    Context.Function.I64x2Add();
    if constexpr (Accumulate) {
      EmitVectorValue(Context.Function, Context.IR, Op->Acc, Context.GuestEntry);
      Context.Function.I64x2Add();
    }
    // The destination may alias either source or accumulator; commit only once
    // all input vectors have been emitted and combined.
    Context.Function.LocalSet(DestinationLocal);
  }
  void EmitUnsignedPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VUAdALP";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} currently supports only 128-bit vectors", Operation);
    Require(IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 {} currently supports only 32-to-64-bit pairwise long", Operation);

    const auto* Op = Context.IR.GetOp<IR::IROp_VUAdALP>(CodeNode);
    const uint32_t DestinationLocal = PairwiseLongDestinationLocal(CodeNode);
    auto& Function = Context.Function;

    // Masking keeps the low dword unsigned; a logical right shift selects the
    // high dword. Both halves then add pairwise across the two i64 lanes.
    EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
    Function.V128Const(Low32Mask);
    Function.V128And();
    EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
    Function.I32Const(32);
    Function.I64x2ShrU();
    Function.I64x2Add();
    EmitVectorValue(Function, Context.IR, Op->Acc, Context.GuestEntry);
    Function.I64x2Add();
    // The final local write happens after both inputs are consumed, preserving
    // destination aliases with the vector or accumulator.
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitVectorPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSADDLP: EmitPairwiseLong<IR::IROp_VSAddLP, false>(Context, CodeNode, IROp, "VSAddLP"); return;
  case IR::IROps::OP_VSADALP: EmitPairwiseLong<IR::IROp_VSAdALP, true>(Context, CodeNode, IROp, "VSAdALP"); return;
  case IR::IROps::OP_VUADALP: EmitUnsignedPairwiseLong(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
