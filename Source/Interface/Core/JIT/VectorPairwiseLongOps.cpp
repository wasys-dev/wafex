// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t PairwiseLongDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 pairwise-long "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitSignedSourceLaneI64(LoweringContext& Context, IR::OrderedNodeWrapper Vector, uint32_t Width, uint8_t Lane) {
    auto& Function = Context.Function;
    EmitVectorValue(Function, Context.IR, Vector, Context.GuestEntry);

    switch (Width) {
    case 8:
      Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not encode pairwise-long i8 lane extract");
      Function.I32Const(24);
      Function.I32Shl();
      Function.I32Const(24);
      Function.I32ShrS();
      Function.I64ExtendI32S();
      return;
    case 16:
      Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not encode pairwise-long i16 lane extract");
      Function.I32Const(16);
      Function.I32Shl();
      Function.I32Const(16);
      Function.I32ShrS();
      Function.I64ExtendI32S();
      return;
    case 32:
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not encode pairwise-long i32 lane extract");
      Function.I64ExtendI32S();
      return;
    default: Require(false, "Wasm64 pairwise-long has unsupported {}-bit source lanes", Width); return;
    }
  }

  void EmitAccumulatorLaneI64(LoweringContext& Context, IR::OrderedNodeWrapper Acc, uint32_t Width, uint8_t Lane) {
    auto& Function = Context.Function;
    EmitVectorValue(Function, Context.IR, Acc, Context.GuestEntry);

    switch (Width) {
    case 16:
      Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not encode pairwise-long i16 accumulator extract");
      Function.I64ExtendI32U();
      return;
    case 32:
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not encode pairwise-long i32 accumulator extract");
      Function.I64ExtendI32U();
      return;
    case 64: Require(Function.I64x2ExtractLane(Lane), "Wasm64 could not encode pairwise-long i64 accumulator extract"); return;
    default: Require(false, "Wasm64 pairwise-long has unsupported {}-bit accumulator lanes", Width); return;
    }
  }

  void EmitReplaceResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Lane) {
    switch (Width) {
    case 16: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not encode pairwise-long i16 lane replace"); return;
    case 32: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not encode pairwise-long i32 lane replace"); return;
    case 64: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not encode pairwise-long i64 lane replace"); return;
    default: Require(false, "Wasm64 pairwise-long has unsupported {}-bit result lanes", Width); return;
    }
  }

  template<typename OpType, bool Accumulate>
  void EmitPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} currently supports only 128-bit vectors", Operation);

    const uint32_t ResultWidth = IR::OpSizeAsBits(IROp->ElementSize);
    Require(ResultWidth == 16 || ResultWidth == 32 || ResultWidth == 64,
            "Wasm64 {} supports only 8-to-16, 16-to-32, or 32-to-64-bit pairwise long", Operation);
    const uint32_t SourceWidth = ResultWidth / 2;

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

    const uint32_t ResultLaneCount = 128 / ResultWidth;

    // Keep the result on the Wasm stack until all source and accumulator lanes
    // have been read. This permits destination/source local aliases.
    Context.Function.V128Const(ZeroVector);
    for (uint32_t Lane = 0; Lane < ResultLaneCount; ++Lane) {
      EmitSignedSourceLaneI64(Context, Op->Vector, SourceWidth, static_cast<uint8_t>(Lane * 2));
      EmitSignedSourceLaneI64(Context, Op->Vector, SourceWidth, static_cast<uint8_t>(Lane * 2 + 1));
      Context.Function.I64Add();

      if constexpr (Accumulate) {
        EmitAccumulatorLaneI64(Context, Op->Acc, ResultWidth, static_cast<uint8_t>(Lane));
        Context.Function.I64Add();
      }

      if (ResultWidth < 64) {
        // Narrow replace operations consume i32 and retain only the target
        // lane's low bits, giving the required modulo-2^width result.
        Context.Function.I32WrapI64();
      }
      EmitReplaceResultLane(Context.Function, ResultWidth, static_cast<uint8_t>(Lane));
    }
    Context.Function.LocalSet(DestinationLocal);
  }
  void EmitUnsignedPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VUAdALP";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} currently supports only 128-bit vectors", Operation);
    Require(IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 {} currently supports only 32-to-64-bit pairwise long", Operation);

    const auto* Op = Context.IR.GetOp<IR::IROp_VUAdALP>(CodeNode);
    const uint32_t DestinationLocal = PairwiseLongDestinationLocal(CodeNode);
    auto& Function = Context.Function;

    // Keep the result on the Wasm stack until all source and accumulator lanes
    // have been read so post-RA source/destination aliases remain safe.
    Function.V128Const(ZeroVector);
    for (uint32_t Lane = 0; Lane < 2; ++Lane) {
      EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane * 2)), "Wasm64 {} could not extract even i32 lane", Operation);
      Function.I64ExtendI32U();
      EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane * 2 + 1)), "Wasm64 {} could not extract odd i32 lane", Operation);
      Function.I64ExtendI32U();
      Function.I64Add();
      EmitAccumulatorLaneI64(Context, Op->Acc, 64, static_cast<uint8_t>(Lane));
      Function.I64Add();
      EmitReplaceResultLane(Function, 64, static_cast<uint8_t>(Lane));
    }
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
