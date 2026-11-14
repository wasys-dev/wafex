// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  using ByteShuffle = std::array<uint8_t, 16>;

  constexpr ByteShuffle ZeroVector {};

  uint32_t VectorNarrowShiftDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector narrow-shift result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector narrow-shift fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector narrow-shift result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t SourceLaneBytes(IR::OpSize NarrowElementSize, const char* Operation) {
    const uint32_t NarrowLaneBytes = static_cast<uint8_t>(NarrowElementSize);
    Require(NarrowLaneBytes == 1 || NarrowLaneBytes == 2 || NarrowLaneBytes == 4,
            "Wasm64 {} supports only 16-to-8, 32-to-16, or 64-to-32-bit narrowing", Operation);
    return NarrowLaneBytes * 2;
  }

  void EmitLogicalShift(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, uint8_t Shift, const char* Operation) {
    Function.I32Const(Shift);
    switch (LaneBytes) {
    case 2: Function.I16x8ShrU(); return;
    case 4: Function.I32x4ShrU(); return;
    case 8: Function.I64x2ShrU(); return;
    default: Require(false, "Wasm64 {} has unsupported {}-byte source lanes", Operation, LaneBytes); return;
    }
  }

  ByteShuffle MakeNarrowShuffle(uint32_t SourceLaneBytes, bool InsertUpperHalf) {
    ByteShuffle Shuffle {};
    const uint32_t NarrowLaneBytes = SourceLaneBytes / 2;

    for (uint32_t OutputByte = 0; OutputByte < Shuffle.size(); ++OutputByte) {
      if (InsertUpperHalf && OutputByte < 8) {
        // VUShrNI2 preserves the already-narrowed lower half byte-for-byte.
        Shuffle[OutputByte] = static_cast<uint8_t>(OutputByte);
      } else if (InsertUpperHalf) {
        const uint32_t NarrowedByte = OutputByte - 8;
        const uint32_t SourceLane = NarrowedByte / NarrowLaneBytes;
        const uint32_t ByteInSourceLane = NarrowedByte % NarrowLaneBytes;
        Shuffle[OutputByte] = static_cast<uint8_t>(16 + SourceLane * SourceLaneBytes + ByteInSourceLane);
      } else if (OutputByte >= 8) {
        // The second shuffle operand is zero, so VUShrNI clears the high half.
        Shuffle[OutputByte] = static_cast<uint8_t>(16 + OutputByte - 8);
      } else {
        // VUShrNI narrows each shifted source lane to its low half, preserving lane order.
        const uint32_t SourceLane = OutputByte / NarrowLaneBytes;
        const uint32_t ByteInSourceLane = OutputByte % NarrowLaneBytes;
        Shuffle[OutputByte] = static_cast<uint8_t>(SourceLane * SourceLaneBytes + ByteInSourceLane);
      }
    }

    return Shuffle;
  }

  void RequireVectorResultSize(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64-bit or 128-bit vector results", Operation);
  }

  template<typename OpType, bool InsertUpperHalf>
  void EmitVectorNarrowShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const char* Operation) {
    if constexpr (InsertUpperHalf) {
      Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit results", Operation);
    } else {
      RequireVectorResultSize(IROp->Size, Operation);
    }

    const uint32_t LaneBytes = SourceLaneBytes(IROp->ElementSize, Operation);
    const uint32_t LaneBits = LaneBytes * 8;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint8_t Shift = Op->BitShift;
    Require(Shift <= LaneBits, "Wasm64 {} shift {} exceeds the {}-bit source lane width", Operation, Shift, LaneBits);
    if constexpr (InsertUpperHalf) {
      Require(Shift != 0, "Wasm64 {} requires a nonzero shift", Operation);
    }

    if constexpr (InsertUpperHalf) {
      // Read both vectors before writing the result so post-RA aliases are safe.
      EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
      EmitVectorValue(Context.Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
      if (Shift == LaneBits) {
        // Wasm SIMD shifts mask counts modulo lane width; explicitly clear this half
        // because the guest narrow-shift operation defines a full-width shift as zero.
        Context.Function.V128Const(ZeroVector);
        Context.Function.V128And();
      } else if (Shift != 0) {
        EmitLogicalShift(Context.Function, LaneBytes, Shift, Operation);
      }

      Require(Context.Function.I8x16Shuffle(MakeNarrowShuffle(LaneBytes, true)), "Wasm64 generated an invalid narrow-shift shuffle");
    } else {
      EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
      if (Shift == LaneBits) {
        // Preserve operand evaluation, then produce the required all-zero narrow result.
        Context.Function.V128Const(ZeroVector);
        Context.Function.V128And();
      } else {
        if (Shift != 0) {
          EmitLogicalShift(Context.Function, LaneBytes, Shift, Operation);
        }
        Context.Function.V128Const(ZeroVector);
        Require(Context.Function.I8x16Shuffle(MakeNarrowShuffle(LaneBytes, false)), "Wasm64 generated an invalid narrow-shift shuffle");
      }
    }

    Context.Function.LocalSet(VectorNarrowShiftDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorNarrowShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUSHRNI: EmitVectorNarrowShift<IR::IROp_VUShrNI, false>(Context, CodeNode, IROp, "VUShrNI"); return;
  case IR::IROps::OP_VUSHRNI2: EmitVectorNarrowShift<IR::IROp_VUShrNI2, true>(Context, CodeNode, IROp, "VUShrNI2"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
