// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t VectorWidthBits(IR::OpSize Size, const char* Operation) {
    const uint32_t Bits = IR::OpSizeAsBits(Size);
    Require(Bits == 64 || Bits == 128, "Wasm64 {} supports only 64-bit or 128-bit vectors (got {} bits)", Operation, Bits);
    return Bits;
  }

  uint32_t LaneWidthBits(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bits = IR::OpSizeAsBits(ElementSize);
    Require(Bits == 8 || Bits == 16 || Bits == 32 || Bits == 64, "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bits)", Operation, Bits);
    return Bits;
  }

  void ValidateVectorOperand(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t RequiredBits, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector operand", Operation);
    if (Value.IsImmediate()) {
      return;
    }

    const auto OperandSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
    const uint32_t OperandBits = IR::OpSizeAsBits(OperandSize);
    Require((OperandBits == 64 || OperandBits == 128) && OperandBits >= RequiredBits,
            "Wasm64 {} vector operand size {} cannot supply a {}-bit value", Operation, OperandBits, RequiredBits);
  }

  uint32_t DestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} result FPR {} is out of range", Operation, Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 {} fixed result FPR {} is out of range", Operation, Destination.Reg);
    } else {
      Require(false, "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    }
    return LocalForRegister(Destination);
  }

  void SignExtendLane(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBits) {
    if (LaneBits == 64) {
      return;
    }

    const int64_t Shift = static_cast<int64_t>(64 - LaneBits);
    Function.I64Const(Shift);
    Function.I64Shl();
    Function.I64Const(Shift);
    Function.I64ShrS();
  }

  void EmitSignedLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint32_t LaneBits,
                      uint8_t Lane, const char* Operation) {
    EmitFPRValue(Function, IR, Vector);
    switch (LaneBits) {
    case 8: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 {} could not extract byte lane {}", Operation, Lane); break;
    case 16: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 {} could not extract word lane {}", Operation, Lane); break;
    case 32: Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract dword lane {}", Operation, Lane); break;
    case 64: Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract qword lane {}", Operation, Lane); return;
    default: Require(false, "Wasm64 {} has an invalid lane width {}", Operation, LaneBits); return;
    }

    Function.I64ExtendI32U();
    SignExtendLane(Function, LaneBits);
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBits, uint8_t Lane, const char* Operation) {
    if (LaneBits < 64) {
      Function.I32WrapI64();
    }

    switch (LaneBits) {
    case 8: Require(Function.I8x16ReplaceLane(Lane), "Wasm64 {} could not replace byte lane {}", Operation, Lane); return;
    case 16: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 {} could not replace word lane {}", Operation, Lane); return;
    case 32: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace dword lane {}", Operation, Lane); return;
    case 64: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 {} could not replace qword lane {}", Operation, Lane); return;
    default: Require(false, "Wasm64 {} has an invalid lane width {}", Operation, LaneBits); return;
    }
  }

  void EmitRoundedRightLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector,
                            uint32_t LaneBits, uint8_t Lane, uint32_t Shift) {
    if (Shift == LaneBits) {
      // Signed rounding at a full-lane shift produces zero for every possible
      // input, including the negative half-way endpoint (which rounds to +0).
      Function.I64Const(0);
      return;
    }

    EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSRSHR");
    Function.I64Const(Shift);
    Function.I64ShrS();

    // Round toward positive infinity by incrementing the arithmetic quotient
    // when the discarded unsigned remainder is at least half the divisor.
    // This avoids adding a rounding bias to the original 64-bit value, which
    // could overflow before the shift.
    EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSRSHR");
    Function.I64Const(static_cast<int64_t>((uint64_t {1} << Shift) - 1));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(uint64_t {1} << (Shift - 1)));
    Function.I64GeU();
    Function.I64ExtendI32U();
    Function.I64Add();
  }

  int64_t SignedMinimum(uint32_t LaneBits) {
    if (LaneBits == 64) {
      return std::numeric_limits<int64_t>::min();
    }
    return -(int64_t {1} << (LaneBits - 1));
  }

  int64_t SignedMaximum(uint32_t LaneBits) {
    if (LaneBits == 64) {
      return std::numeric_limits<int64_t>::max();
    }
    return (int64_t {1} << (LaneBits - 1)) - 1;
  }

  void EmitShiftedLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint32_t LaneBits,
                       uint8_t Lane, uint32_t Shift) {
    EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSQSHL");
    Function.I64Const(Shift);
    Function.I64Shl();

    if (LaneBits < 64) {
      const uint64_t LaneMask = (uint64_t {1} << LaneBits) - 1;
      Function.I64Const(static_cast<int64_t>(LaneMask));
      Function.I64And();
      SignExtendLane(Function, LaneBits);
    }
  }

  void EmitSaturatingLeftLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector,
                              uint32_t LaneBits, uint8_t Lane, uint32_t Shift) {
    if (Shift == 0) {
      EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSQSHL");
      return;
    }

    // Push the sign-dependent saturation endpoint as the true select value.
    Function.I64Const(SignedMinimum(LaneBits));
    Function.I64Const(SignedMaximum(LaneBits));
    EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSQSHL");
    Function.I64Const(0);
    Function.I64LtS();
    Function.Select();

    // Compute the lane-width-wrapped result. Reversing the shift and comparing
    // with the source detects signed overflow without a wider-than-64-bit type.
    EmitShiftedLane(Function, IR, Vector, LaneBits, Lane, Shift);
    EmitShiftedLane(Function, IR, Vector, LaneBits, Lane, Shift);
    Function.I64Const(Shift);
    Function.I64ShrS();
    EmitSignedLane(Function, IR, Vector, LaneBits, Lane, "VSQSHL");
    Function.I64Ne();
    Function.Select();
  }

  template<typename OpType>
  void EmitVectorSaturatingShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool RoundingRight, const char* Operation) {
    const uint32_t VectorBits = VectorWidthBits(IROp->Size, Operation);
    const uint32_t LaneBits = LaneWidthBits(IROp->ElementSize, Operation);
    Require(VectorBits % LaneBits == 0, "Wasm64 {} lane width {} does not divide vector width {}", Operation, LaneBits, VectorBits);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->Vector, VectorBits, Operation);

    const uint32_t Shift = Op->BitShift;
    if (RoundingRight) {
      Require(Shift >= 1 && Shift <= LaneBits, "Wasm64 VSRSHR shift {} is outside the ARM range 1..{}", Shift, LaneBits);
    } else {
      Require(Shift < LaneBits, "Wasm64 VSQSHL shift {} is outside the ARM range 0..{}", Shift, LaneBits - 1);
    }

    // Construct in a fresh v128 stack value. The input is reloaded by lane and
    // the destination is written only after every source lane has been read,
    // preserving FPR/FPRFixed source-destination aliasing.
    Context.Function.V128Const(ZeroVector);
    const uint32_t LaneCount = VectorBits / LaneBits;
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      const uint8_t LaneIndex = static_cast<uint8_t>(Lane);
      if (RoundingRight) {
        EmitRoundedRightLane(Context.Function, Context.IR, Op->Vector, LaneBits, LaneIndex, Shift);
      } else {
        EmitSaturatingLeftLane(Context.Function, Context.IR, Op->Vector, LaneBits, LaneIndex, Shift);
      }
      EmitReplaceLane(Context.Function, LaneBits, LaneIndex, Operation);
    }

    Context.Function.LocalSet(DestinationLocal(CodeNode, Operation));
  }
} // namespace

void EmitVectorSaturatingShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSRSHR: EmitVectorSaturatingShift<IR::IROp_VSRSHR>(Context, CodeNode, IROp, true, "VSRSHR"); return;
  case IR::IROps::OP_VSQSHL: EmitVectorSaturatingShift<IR::IROp_VSQSHL>(Context, CodeNode, IROp, false, "VSQSHL"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
