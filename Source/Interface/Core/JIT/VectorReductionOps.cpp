// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t RequireElementWidth(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(ElementSize);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64,
            "Wasm64 {} supports only 8/16/32/64-bit elements", Operation);
    return Width;
  }

  void Require128BitVector(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
  }

  bool IsDeadReductionResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return LocalForRegister(Destination);
  }

  void EmitExtractLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Lane) {
    switch (Width) {
    case 8: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not encode i8x16.extract_lane_u"); return;
    case 16: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not encode i16x8.extract_lane_u"); return;
    case 32: Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not encode i32x4.extract_lane"); return;
    case 64: Require(Function.I64x2ExtractLane(Lane), "Wasm64 could not encode i64x2.extract_lane"); return;
    default: Require(false, "Wasm64 vector reduction has unsupported {}-bit lane", Width); return;
    }
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Lane) {
    switch (Width) {
    case 8: Require(Function.I8x16ReplaceLane(Lane), "Wasm64 could not encode i8x16.replace_lane"); return;
    case 16: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not encode i16x8.replace_lane"); return;
    case 32: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not encode i32x4.replace_lane"); return;
    case 64: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not encode i64x2.replace_lane"); return;
    default: Require(false, "Wasm64 vector reduction has unsupported {}-bit lane", Width); return;
    }
  }

  void EmitLaneAsI64(LoweringContext& Context, IR::OrderedNodeWrapper Vector, uint32_t Width, uint8_t Lane) {
    EmitVectorValue(Context.Function, Context.IR, Vector, Context.GuestEntry);
    EmitExtractLane(Context.Function, Width, Lane);
    if (Width < 64) {
      // Narrow SIMD extracts produce i32; widen as unsigned for arithmetic and
      // comparisons while keeping the lane's bit pattern intact.
      Context.Function.I64ExtendI32U();
    }
  }

  void EmitVectorPopcount(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require128BitVector(IROp->Size, "VPopcount");
    const uint32_t Width = RequireElementWidth(IROp->ElementSize, "VPopcount");
    if (IsDeadReductionResult(CodeNode, "VPopcount")) {
      return;
    }
    const auto* Op = Context.IR.GetOp<IR::IROp_VPopcount>(CodeNode);
    const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode, "VPopcount");

    if (Width == 8) {
      // WebAssembly's byte popcount directly matches all 16 byte lanes.
      EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
      Context.Function.I8x16Popcnt();
      Context.Function.LocalSet(DestinationLocal);
      return;
    }

    // Build the result on the operand stack, reading every source lane before
    // writing the destination local. This remains safe when source and result
    // are assigned to the same FPR local.
    Context.Function.V128Const(ZeroVector);
    const uint32_t LaneCount = 128 / Width;
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitLaneAsI64(Context, Op->Vector, Width, static_cast<uint8_t>(Lane));
      Context.Function.I64Popcnt();
      if (Width < 64) {
        Context.Function.I32WrapI64();
      }
      EmitReplaceLane(Context.Function, Width, static_cast<uint8_t>(Lane));
    }
    Context.Function.LocalSet(DestinationLocal);
  }

  enum class ReductionKind {
    Add,
    UnsignedMin,
    UnsignedMax,
  };

  template<typename OpType>
  void EmitReduction(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, ReductionKind Kind) {
    const char* const Operation = Kind == ReductionKind::Add ? "VAddV" : (Kind == ReductionKind::UnsignedMin ? "VUMinV" : "VUMaxV");
    Require128BitVector(IROp->Size, Operation);
    const uint32_t Width = RequireElementWidth(IROp->ElementSize, Operation);
    if (IsDeadReductionResult(CodeNode, Operation)) {
      return;
    }
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode, Operation);
    const uint32_t LaneCount = 128 / Width;

    if (Kind == ReductionKind::Add && Width == 16) {
      // PSADBW uses this shape for eight unsigned byte differences.
      // All four widened pair sums fit in i32 even for arbitrary u16 input.
      // Store only after consuming the source, which may alias the destination.
      Context.Function.V128Const(ZeroVector);
      EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
      Context.Function.I32x4ExtaddPairwiseI16x8U();
      Context.Function.LocalSet(DestinationLocal);
      for (uint8_t Lane = 0; Lane < 4; ++Lane) {
        Context.Function.LocalGet(DestinationLocal);
        Require(Context.Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract pair sum", Operation);
        if (Lane) Context.Function.I32Add();
      }
      // replace_lane truncates to the low 16 bits and leaves the other lanes zero.
      Require(Context.Function.I16x8ReplaceLane(0), "Wasm64 {} could not insert reduced i16 result", Operation);
      Context.Function.LocalSet(DestinationLocal);
      return;
    }

    if (Kind == ReductionKind::Add) {
      // Accumulate directly on the Wasm operand stack with a single trailing
      // mask (modular addition commutes with low-bit masking).
      Context.Function.V128Const(ZeroVector);
      EmitLaneAsI64(Context, Op->Vector, Width, 0);
      for (uint32_t Lane = 1; Lane < LaneCount; ++Lane) {
        EmitLaneAsI64(Context, Op->Vector, Width, static_cast<uint8_t>(Lane));
        Context.Function.I64Add();
      }
      if (Width < 64) {
        Context.Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
        Context.Function.I64And();
        Context.Function.I32WrapI64();
      }
      EmitReplaceLane(Context.Function, Width, 0);
      Context.Function.LocalSet(DestinationLocal);
      return;
    }

    if (Kind == ReductionKind::UnsignedMin && Width == 32) {
      constexpr std::array<uint8_t, 16> SwapAdjacentDwords {
        4, 5, 6, 7, 0, 1, 2, 3, 12, 13, 14, 15, 8, 9, 10, 11,
      };
      constexpr std::array<uint8_t, 16> SwapDwordPairs {
        8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7,
      };
      constexpr std::array<uint8_t, 16> KeepLowDword {
        0, 1, 2, 3, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27,
      };

      // Reduce four unsigned dwords as two min pairs, then one final pair.
      // Saving only after the input read keeps in-place VUMinV valid.
      EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
      Context.Function.LocalTee(DestinationLocal);
      Context.Function.LocalGet(DestinationLocal);
      Context.Function.LocalGet(DestinationLocal);
      Require(Context.Function.I8x16Shuffle(SwapAdjacentDwords), "Wasm64 {} could not swap adjacent dwords", Operation);
      Context.Function.I32x4MinU();
      Context.Function.LocalTee(DestinationLocal);
      Context.Function.LocalGet(DestinationLocal);
      Context.Function.LocalGet(DestinationLocal);
      Require(Context.Function.I8x16Shuffle(SwapDwordPairs), "Wasm64 {} could not swap dword pairs", Operation);
      Context.Function.I32x4MinU();
      Context.Function.V128Const(ZeroVector);
      Require(Context.Function.I8x16Shuffle(KeepLowDword), "Wasm64 {} could not clear upper result lanes", Operation);
      Context.Function.LocalSet(DestinationLocal);
      return;
    }

    // Seed from lane zero. The source stays in its original local until every
    // lane has been consumed, so an output/input local alias is safe.
    EmitLaneAsI64(Context, Op->Vector, Width, 0);
    Context.Function.LocalSet(WasmScratchLocal0);

    for (uint32_t Lane = 1; Lane < LaneCount; ++Lane) {
      EmitLaneAsI64(Context, Op->Vector, Width, static_cast<uint8_t>(Lane));
      Context.Function.LocalSet(WasmScratchLocal1);

      // select(value, accumulator, condition), where condition chooses
      // value precisely when it is the smaller/larger unsigned candidate.
      Context.Function.LocalGet(WasmScratchLocal1);
      Context.Function.LocalGet(WasmScratchLocal0);
      if (Kind == ReductionKind::UnsignedMin) {
        Context.Function.LocalGet(WasmScratchLocal1);
        Context.Function.LocalGet(WasmScratchLocal0);
      } else {
        Context.Function.LocalGet(WasmScratchLocal0);
        Context.Function.LocalGet(WasmScratchLocal1);
      }
      Context.Function.I64LtU();
      Context.Function.Select();
      Context.Function.LocalSet(WasmScratchLocal0);
    }

    // Reductions return a zero-extended scalar in lane zero. Explicitly zero
    // every other vector bit before inserting that scalar result.
    Context.Function.V128Const(ZeroVector);
    Context.Function.LocalGet(WasmScratchLocal0);
    if (Width < 64) {
      Context.Function.I32WrapI64();
    }
    EmitReplaceLane(Context.Function, Width, 0);
    Context.Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitVectorReduction(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VPOPCOUNT: EmitVectorPopcount(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VADDV: EmitReduction<IR::IROp_VAddV>(Context, CodeNode, IROp, ReductionKind::Add); return;
  case IR::IROps::OP_VUMINV: EmitReduction<IR::IROp_VUMinV>(Context, CodeNode, IROp, ReductionKind::UnsignedMin); return;
  case IR::IROps::OP_VUMAXV: EmitReduction<IR::IROp_VUMaxV>(Context, CodeNode, IROp, ReductionKind::UnsignedMax); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
