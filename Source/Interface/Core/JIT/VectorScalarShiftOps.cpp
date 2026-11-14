// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  enum class ShiftKind {
    Left,
    LogicalRight,
    ArithmeticRight,
  };

  uint32_t VectorIntegerLaneBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t LaneBytes = static_cast<uint8_t>(ElementSize);
    Require(LaneBytes == 1 || LaneBytes == 2 || LaneBytes == 4 || LaneBytes == 8,
            "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bytes)", Operation, LaneBytes);
    return LaneBytes;
  }

  uint32_t FPRValueBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation,
                            const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (Value.IsImmediate()) {
      // A physical FPR reference has no IR header size. EmitFPRValue reads the
      // full allocated FPR local, which is the existing 128-bit convention.
      return 128;
    }

    const uint32_t Width = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(Width == 64 || Width == 128, "Wasm64 {} {} operand must be a 64/128-bit FPR value (got {} bits)", Operation,
            OperandName, Width);
    return Width;
  }

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper half of its 64-bit result", Operation);
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector scalar "
                                                                                                                 "shift result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitLaneShift(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, ShiftKind Kind) {
    switch (LaneBytes) {
    case 1:
      if (Kind == ShiftKind::Left) {
        Function.I8x16Shl();
      } else if (Kind == ShiftKind::LogicalRight) {
        Function.I8x16ShrU();
      } else {
        Function.I8x16ShrS();
      }
      return;
    case 2:
      if (Kind == ShiftKind::Left) {
        Function.I16x8Shl();
      } else if (Kind == ShiftKind::LogicalRight) {
        Function.I16x8ShrU();
      } else {
        Function.I16x8ShrS();
      }
      return;
    case 4:
      if (Kind == ShiftKind::Left) {
        Function.I32x4Shl();
      } else if (Kind == ShiftKind::LogicalRight) {
        Function.I32x4ShrU();
      } else {
        Function.I32x4ShrS();
      }
      return;
    case 8:
      if (Kind == ShiftKind::Left) {
        Function.I64x2Shl();
      } else if (Kind == ShiftKind::LogicalRight) {
        Function.I64x2ShrU();
      } else {
        Function.I64x2ShrS();
      }
      return;
    default: Require(false, "unreachable Wasm64 vector scalar shift lane size {}", LaneBytes); return;
    }
  }

  template<typename OpType>
  void EmitVectorShiftWide(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, ShiftKind Kind, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 {} supports only 64/128-bit vectors", Operation);
    const uint32_t LaneBytes = VectorIntegerLaneBytes(IROp->ElementSize, Operation);
    const uint32_t LaneBits = LaneBytes * 8;
    const uint32_t RangeShift = LaneBytes == 8 ? 6 : LaneBits == 32 ? 5 : LaneBits == 16 ? 4 : 3;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t SourceWidth = FPRValueBitWidth(Context.IR, Op->Vector, Operation, "data");
    const uint32_t CountWidth = FPRValueBitWidth(Context.IR, Op->ShiftScalar, Operation, "shift-count");
    Require(SourceWidth >= IR::OpSizeAsBits(IROp->Size), "Wasm64 {} data operand is narrower than its {}-bit result", Operation,
            IR::OpSizeAsBits(IROp->Size));
    Require(CountWidth >= 64, "Wasm64 {} shift-count operand does not contain the low 64-bit count", Operation);
    const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode);

    const auto EmitData = [&]() {
      EmitFPRValue(Context.Function, Context.IR, Op->Vector);
      if (IROp->Size == IR::OpSize::i64Bit) {
        // Only the low qword is part of an MMX value; don't feed an undefined
        // high qword to the SIMD instruction and always materialize zero above it.
        EmitClearUpper64(Context.Function, Operation);
      }
    };
    const auto EmitResult = [&]() {
      if (IROp->Size == IR::OpSize::i64Bit) EmitClearUpper64(Context.Function, Operation);
      Context.Function.LocalSet(DestinationLocal);
    };

    // The x86 wide-shift IR takes its count from the low unsigned 64 bits of
    // ShiftScalar. Counts at least as large as the lane width saturate to the
    // architectural zero (left/logical-right) or sign-fill (arithmetic-right)
    // result.
    EmitFPRValue(Context.Function, Context.IR, Op->ShiftScalar);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract the low 64-bit shift count");
    Context.Function.I64Const(static_cast<int64_t>(RangeShift));
    Context.Function.I64ShrU();
    Context.Function.I64Eqz();
    Context.Function.If();
    EmitData();
    EmitFPRValue(Context.Function, Context.IR, Op->ShiftScalar);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract the low 64-bit shift count");
    Context.Function.I32WrapI64();
    EmitLaneShift(Context.Function, LaneBytes, Kind);
    EmitResult();
    Context.Function.Else();
    if (Kind != ShiftKind::ArithmeticRight) {
      Context.Function.V128Const(ZeroVector);
    } else {
      EmitData();
      Context.Function.I32Const(static_cast<int32_t>(LaneBits - 1));
      EmitLaneShift(Context.Function, LaneBytes, Kind);
    }
    EmitResult();
    Context.Function.End();
  }
} // namespace

void EmitVectorScalarShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUSHLSWIDE: EmitVectorShiftWide<IR::IROp_VUShlSWide>(Context, CodeNode, IROp, ShiftKind::Left, "VUShlSWide"); return;
  case IR::IROps::OP_VUSHRSWIDE:
    EmitVectorShiftWide<IR::IROp_VUShrSWide>(Context, CodeNode, IROp, ShiftKind::LogicalRight, "VUShrSWide");
    return;
  case IR::IROps::OP_VSSHRSWIDE:
    EmitVectorShiftWide<IR::IROp_VSShrSWide>(Context, CodeNode, IROp, ShiftKind::ArithmeticRight, "VSShrSWide");
    return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
