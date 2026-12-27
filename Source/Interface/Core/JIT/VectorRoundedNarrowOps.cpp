// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  using ByteShuffle = std::array<uint8_t, 16>;

  constexpr ByteShuffle ZeroVector {};

  uint32_t RoundedNarrowDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 rounded-narrow result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 rounded-narrow fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 rounded-narrow result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t SourceLaneBytes(IR::OpSize NarrowElementSize, const char* Operation) {
    const uint32_t NarrowLaneBytes = static_cast<uint8_t>(NarrowElementSize);
    Require(NarrowLaneBytes == 1 || NarrowLaneBytes == 2 || NarrowLaneBytes == 4,
            "Wasm64 {} supports only 16-to-8, 32-to-16, or 64-to-32-bit narrowing", Operation);
    return NarrowLaneBytes * 2;
  }

  uint32_t SourceVectorBits(const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, const char* Operation) {
    Require(!Vector.IsInvalid(), "Wasm64 {} received an invalid source vector", Operation);
    if (Vector.IsImmediate()) {
      // Physical FPR references have no IR header size; they use the usual v128 local.
      return 128;
    }

    const uint32_t Bits = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Vector)->Size);
    Require(Bits == 64 || Bits == 128, "Wasm64 {} source must be a 64/128-bit vector (got {} bits)", Operation, Bits);
    return Bits;
  }

  uint32_t RoundedNarrowPairSourceBits(const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint32_t RequiredBits,
                                       const char* Operation) {
    Require(!Vector.IsInvalid(), "Wasm64 {} received an invalid source vector", Operation);
    if (Vector.IsImmediate()) {
      if (RequiredBits == 256) {
        // An i256 allocated physical FPR is encoded as an immediate register
        // reference after allocation. Fixed FPRs are architectural XMM values,
        // so they cannot stand in for an i256 pair here.
        const IR::PhysicalRegister Register(Vector);
        Require(Register.AsRegClass() == IR::RegClass::FPR,
                "Wasm64 {} i256 source must use an allocated FPR pair", Operation);
        Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} i256 source FPR {} is out of range", Operation, Register.Reg);
        return 256;
      }
      return 128;
    }

    const uint32_t Bits = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Vector)->Size);
    Require(Bits == 64 || Bits == 128 || Bits == 256,
            "Wasm64 {} source must be a 64/128/256-bit vector (got {} bits)", Operation, Bits);
    return Bits;
  }

  IR::PhysicalRegister RoundedNarrowI256OperandRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, const char* Operation) {
    Require(!Vector.IsInvalid(), "Wasm64 {} received an invalid i256 source", Operation);
    if (!Vector.IsImmediate()) {
      const IR::OpSize SourceSize = IR.GetOp<IR::IROp_Header>(Vector)->Size;
      Require(SourceSize == IR::OpSize::i256Bit, "Wasm64 {} i256 source must be 256 bits (got {} bits)", Operation,
              IR::OpSizeAsBits(SourceSize));
    }

    const IR::PhysicalRegister Register =
      Vector.IsImmediate() ? IR::PhysicalRegister(Vector) : IR::PhysicalRegister(IR.GetNode(Vector));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 source must use an allocated FPR pair", Operation);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} i256 source FPR {} is out of range", Operation, Register.Reg);
    return Register;
  }

  uint32_t RoundedNarrowDestinationHighLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
    return HighLocalForRegister(Destination);
  }

  void EmitRoundedNarrowOperandHalf(LoweringContext& Context, IR::OrderedNodeWrapper Vector, uint32_t Half, const char* Operation) {
    Require(Half < 2, "Wasm64 {} requested invalid i256 source half {}", Operation, Half);
    const IR::PhysicalRegister Register = RoundedNarrowI256OperandRegister(Context.IR, Vector, Operation);
    Context.Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
  }

  void EmitUnsignedShift(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, uint8_t Shift, const char* Operation) {
    Function.I32Const(Shift);
    switch (LaneBytes) {
    case 2: Function.I16x8ShrU(); return;
    case 4: Function.I32x4ShrU(); return;
    case 8: Function.I64x2ShrU(); return;
    default: Require(false, "Wasm64 {} has unsupported {}-byte source lanes", Operation, LaneBytes); return;
    }
  }

  void EmitLaneOnes(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, const char* Operation) {
    switch (LaneBytes) {
    case 2:
      Function.I32Const(1);
      Function.I16x8Splat();
      return;
    case 4:
      Function.I32Const(1);
      Function.I32x4Splat();
      return;
    case 8:
      Function.I64Const(1);
      Function.I64x2Splat();
      return;
    default: Require(false, "Wasm64 {} has unsupported {}-byte source lanes", Operation, LaneBytes); return;
    }
  }

  void EmitLaneAdd(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, const char* Operation) {
    switch (LaneBytes) {
    case 2: Function.I16x8Add(); return;
    case 4: Function.I32x4Add(); return;
    case 8: Function.I64x2Add(); return;
    default: Require(false, "Wasm64 {} has unsupported {}-byte source lanes", Operation, LaneBytes); return;
    }
  }

  void EmitRoundedShift(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t LaneBytes, uint8_t Shift,
                       const char* Operation) {
    const uint32_t LaneBits = LaneBytes * 8;

    // Round with (x >> shift) + ((x >> (shift - 1)) & 1), using logical shifts
    // so adding a bias cannot overflow the source lane. Wasm SIMD masks shift
    // counts, so spell out x >> lane-width as zero.
    if (Shift == LaneBits) {
      Function.V128Const(ZeroVector);
    } else {
      Function.LocalGet(SourceLocal);
      EmitUnsignedShift(Function, LaneBytes, Shift, Operation);
    }

    Function.LocalGet(SourceLocal);
    EmitUnsignedShift(Function, LaneBytes, static_cast<uint8_t>(Shift - 1), Operation);
    EmitLaneOnes(Function, LaneBytes, Operation);
    Function.V128And();
    EmitLaneAdd(Function, LaneBytes, Operation);
  }

  uint32_t NarrowedSourceByte(uint32_t OutputByte, uint32_t SourceLaneBytes) {
    const uint32_t NarrowLaneBytes = SourceLaneBytes / 2;
    const uint32_t SourceLane = OutputByte / NarrowLaneBytes;
    const uint32_t ByteInNarrowLane = OutputByte % NarrowLaneBytes;
    return SourceLane * SourceLaneBytes + ByteInNarrowLane;
  }

  ByteShuffle MakeSingleNarrowShuffle(uint32_t SourceLaneBytes) {
    ByteShuffle Shuffle {};
    for (uint32_t OutputByte = 0; OutputByte < Shuffle.size(); ++OutputByte) {
      if (OutputByte < 8) {
        Shuffle[OutputByte] = static_cast<uint8_t>(NarrowedSourceByte(OutputByte, SourceLaneBytes));
      } else {
        // The second shuffle input is zero, clearing the upper result half.
        Shuffle[OutputByte] = static_cast<uint8_t>(16 + OutputByte - 8);
      }
    }
    return Shuffle;
  }

  ByteShuffle MakePairNarrowShuffle(uint32_t SourceLaneBytes) {
    ByteShuffle Shuffle {};
    for (uint32_t OutputByte = 0; OutputByte < Shuffle.size(); ++OutputByte) {
      if (OutputByte < 8) {
        Shuffle[OutputByte] = static_cast<uint8_t>(NarrowedSourceByte(OutputByte, SourceLaneBytes));
      } else {
        Shuffle[OutputByte] = static_cast<uint8_t>(16 + NarrowedSourceByte(OutputByte - 8, SourceLaneBytes));
      }
    }
    return Shuffle;
  }

  void EmitVectorRoundedNarrowSingle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VRSHRN";
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 {} supports only 64-bit or 128-bit results", Operation);

    const uint32_t LaneBytes = SourceLaneBytes(IROp->ElementSize, Operation);
    const uint32_t LaneBits = LaneBytes * 8;
    const auto* Op = Context.IR.GetOp<IR::IROp_VRSHRN>(CodeNode);
    const uint8_t Shift = Op->BitShift;
    Require(Shift > 0 && Shift <= LaneBits, "Wasm64 {} shift {} is outside 1..{}", Operation, Shift, LaneBits);
    Require(SourceVectorBits(Context.IR, Op->Vector, Operation) >= IR::OpSizeAsBits(IROp->Size),
            "Wasm64 {} source is narrower than its {}-bit register size", Operation, IR::OpSizeAsBits(IROp->Size));

    const uint32_t DestinationLocal = RoundedNarrowDestinationLocal(CodeNode);

    // Materialize before writing the destination so tied/post-RA aliases are safe.
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    if (IROp->Size == IR::OpSize::i64Bit) {
      Context.Function.I64Const(0);
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear unused source bits", Operation);
    }
    Context.Function.LocalSet(WasmSystemVectorLocal);

    EmitRoundedShift(Context.Function, WasmSystemVectorLocal, LaneBytes, Shift, Operation);
    Context.Function.V128Const(ZeroVector);
    Require(Context.Function.I8x16Shuffle(MakeSingleNarrowShuffle(LaneBytes)), "Wasm64 {} generated an invalid narrowing shuffle", Operation);
    Context.Function.LocalSet(DestinationLocal);
  }

  void EmitVectorRoundedNarrowPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VRSHRNPair";
    Require(IROp->Size == IR::OpSize::i128Bit || IROp->Size == IR::OpSize::i256Bit,
            "Wasm64 {} supports only 128-bit or 256-bit results", Operation);

    const uint32_t LaneBytes = SourceLaneBytes(IROp->ElementSize, Operation);
    const uint32_t LaneBits = LaneBytes * 8;
    const auto* Op = Context.IR.GetOp<IR::IROp_VRSHRNPair>(CodeNode);
    const uint8_t Shift = Op->BitShift;
    Require(Shift > 0 && Shift <= LaneBits, "Wasm64 {} shift {} is outside 1..{}", Operation, Shift, LaneBits);
    const uint32_t ResultBits = IR::OpSizeAsBits(IROp->Size);
    Require(RoundedNarrowPairSourceBits(Context.IR, Op->VectorLower, ResultBits, Operation) >= ResultBits,
            "Wasm64 {} lower source is narrower than its {}-bit result", Operation, ResultBits);
    Require(RoundedNarrowPairSourceBits(Context.IR, Op->VectorUpper, ResultBits, Operation) >= ResultBits,
            "Wasm64 {} upper source is narrower than its {}-bit result", Operation, ResultBits);

    if (IROp->Size == IR::OpSize::i256Bit) {
      const uint32_t DestinationLowLocal = RoundedNarrowDestinationLocal(CodeNode);
      const uint32_t DestinationHighLocal = RoundedNarrowDestinationHighLocal(CodeNode, Operation);

      // Each 128-bit half contributes its narrowed lanes from both inputs.
      // Keep both output halves on the stack until every source half is read,
      // so a tied destination cannot overwrite either i256 input early.
      for (uint32_t Half = 0; Half < 2; ++Half) {
        EmitRoundedNarrowOperandHalf(Context, Op->VectorLower, Half, Operation);
        Context.Function.LocalSet(WasmSystemVectorLocal);
        EmitRoundedNarrowOperandHalf(Context, Op->VectorUpper, Half, Operation);
        Context.Function.LocalSet(WasmSecondaryVectorLocal);

        EmitRoundedShift(Context.Function, WasmSystemVectorLocal, LaneBytes, Shift, Operation);
        EmitRoundedShift(Context.Function, WasmSecondaryVectorLocal, LaneBytes, Shift, Operation);
        Require(Context.Function.I8x16Shuffle(MakePairNarrowShuffle(LaneBytes)),
                "Wasm64 {} generated an invalid i256 narrowing shuffle", Operation);
      }
      Context.Function.LocalSet(DestinationHighLocal);
      Context.Function.LocalSet(DestinationLowLocal);
      return;
    }

    const uint32_t DestinationLocal = RoundedNarrowDestinationLocal(CodeNode);

    // Copy both inputs before the final destination write, preserving aliases.
    EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
    Context.Function.LocalSet(WasmSecondaryVectorLocal);

    EmitRoundedShift(Context.Function, WasmSystemVectorLocal, LaneBytes, Shift, Operation);
    EmitRoundedShift(Context.Function, WasmSecondaryVectorLocal, LaneBytes, Shift, Operation);
    Require(Context.Function.I8x16Shuffle(MakePairNarrowShuffle(LaneBytes)), "Wasm64 {} generated an invalid narrowing shuffle", Operation);
    Context.Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitVectorRoundedNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VRSHRN: EmitVectorRoundedNarrowSingle(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VRSHRNPAIR: EmitVectorRoundedNarrowPair(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
