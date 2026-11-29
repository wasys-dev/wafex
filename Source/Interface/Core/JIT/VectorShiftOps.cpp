// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitZeroVector(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(0);
    Function.I64x2Splat();
  }

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper 64 bits", Operation);
  }

  enum class ShiftKind {
    Left,
    LogicalRight,
    ArithmeticRight,
  };

  void RequireSupportedVectorWidth(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit || Size == IR::OpSize::i256Bit,
            "Wasm64 {} supports only 64-bit, 128-bit, or 256-bit vectors", Operation);
  }

  uint32_t ShiftDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector shift "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitLaneShift(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, ShiftKind Kind, const char* Operation) {
    switch (LaneBytes) {
    case 1:
      switch (Kind) {
      case ShiftKind::Left: Function.I8x16Shl(); return;
      case ShiftKind::LogicalRight: Function.I8x16ShrU(); return;
      case ShiftKind::ArithmeticRight: Function.I8x16ShrS(); return;
      }
      break;
    case 2:
      switch (Kind) {
      case ShiftKind::Left: Function.I16x8Shl(); return;
      case ShiftKind::LogicalRight: Function.I16x8ShrU(); return;
      case ShiftKind::ArithmeticRight: Function.I16x8ShrS(); return;
      }
      break;
    case 4:
      switch (Kind) {
      case ShiftKind::Left: Function.I32x4Shl(); return;
      case ShiftKind::LogicalRight: Function.I32x4ShrU(); return;
      case ShiftKind::ArithmeticRight: Function.I32x4ShrS(); return;
      }
      break;
    case 8:
      switch (Kind) {
      case ShiftKind::Left: Function.I64x2Shl(); return;
      case ShiftKind::LogicalRight: Function.I64x2ShrU(); return;
      case ShiftKind::ArithmeticRight: Function.I64x2ShrS(); return;
      }
      break;
    default: Require(false, "Wasm64 {} does not support {}-byte lanes", Operation, LaneBytes); return;
    }

    Require(false, "Wasm64 {} has an invalid shift kind", Operation);
  }

  IR::PhysicalRegister AllocatedI256ShiftSource(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid i256 source", Operation);
    if (!Value.IsImmediate()) {
      const auto SourceSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i256Bit,
              "Wasm64 {} i256 source must be 256 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 source must use an allocated FPR pair", Operation);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} allocated i256 source FPR {} is out of range", Operation, Register.Reg);
    return Register;
  }

  uint32_t AllocatedI256ShiftDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} allocated i256 destination FPR {} is out of range", Operation,
            Destination.Reg);
    return LocalForRegister(Destination);
  }

  void EmitVectorShiftHalf(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t LaneBytes, ShiftKind Kind,
                           uint32_t Shift, bool ProducesZero, const char* Operation) {
    if (ProducesZero) {
      EmitZeroVector(Function);
      return;
    }

    Function.LocalGet(SourceLocal);
    if (Shift != 0) {
      Function.I32Const(static_cast<int32_t>(Shift));
      EmitLaneShift(Function, LaneBytes, Kind, Operation);
    }
  }

  template<typename OpType>
  void EmitVectorShiftImmediate(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, ShiftKind Kind, const char* Operation) {
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t LaneBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(LaneBytes == 1 || LaneBytes == 2 || LaneBytes == 4 || LaneBytes == 8,
            "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bytes)", Operation, LaneBytes);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t LaneBits = LaneBytes * 8;
    uint32_t Shift = Op->BitShift;
    if (Kind == ShiftKind::ArithmeticRight && Shift >= LaneBits) {
      Shift = LaneBits - 1;
    }

    const bool ProducesZero = Kind != ShiftKind::ArithmeticRight && Op->BitShift >= LaneBits;
    if (IROp->Size == IR::OpSize::i256Bit) {
      const IR::PhysicalRegister Source = AllocatedI256ShiftSource(Context.IR, Op->Vector, Operation);
      const uint32_t SourceLow = LocalForRegister(Source);
      const uint32_t SourceHigh = HighLocalForRegister(Source);
      const uint32_t DestinationLow = AllocatedI256ShiftDestinationLocal(CodeNode, Operation);
      const uint32_t DestinationHigh = HighLocalForRegister(IR::PhysicalRegister(CodeNode));

      if (!ProducesZero && Shift == 0 && SourceLow == DestinationLow && SourceHigh == DestinationHigh) {
        return;
      }

      // Leave both halves on the Wasm operand stack before writing either
      // destination local. This preserves the source when the shift is tied
      // and the destination aliases it.
      EmitVectorShiftHalf(Context.Function, SourceLow, LaneBytes, Kind, Shift, ProducesZero, Operation);
      EmitVectorShiftHalf(Context.Function, SourceHigh, LaneBytes, Kind, Shift, ProducesZero, Operation);
      Context.Function.LocalSet(DestinationHigh);
      Context.Function.LocalSet(DestinationLow);
      return;
    }

    const uint32_t DestLocal = ShiftDestinationLocal(CodeNode);
    if (ProducesZero) {
      EmitZeroVector(Context.Function);
      Context.Function.LocalSet(DestLocal);
      return;
    }

    if (Shift == 0 && IROp->Size == IR::OpSize::i128Bit && !Op->Vector.IsInvalid()) {
      const IR::PhysicalRegister SrcReg =
        Op->Vector.IsImmediate() ? IR::PhysicalRegister(Op->Vector) : IR::PhysicalRegister(Context.IR.GetNode(Op->Vector));
      const bool ValidSourceSize =
        Op->Vector.IsImmediate() || Context.IR.GetOp<IR::IROp_Header>(Op->Vector)->Size == IR::OpSize::i128Bit;
      if (ValidSourceSize && (SrcReg.AsRegClass() == IR::RegClass::FPR || SrcReg.AsRegClass() == IR::RegClass::FPRFixed) &&
          LocalForRegister(SrcReg) == DestLocal) {
        return;
      }
    }

    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    if (Shift != 0) {
      Context.Function.I32Const(static_cast<int32_t>(Shift));
      EmitLaneShift(Context.Function, LaneBytes, Kind, Operation);
    }

    if (IROp->Size == IR::OpSize::i64Bit) {
      // SIMD operators work on the full Wasm v128 local. FEX's 64-bit result
      // only defines the low half, so clear any stale high-half bits after
      // both the shift and the zero-shift copy path.
      EmitClearUpper64(Context.Function, Operation);
    }
    Context.Function.LocalSet(DestLocal);
  }
} // namespace

void EmitVectorShiftImmediate(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSHLI: EmitVectorShiftImmediate<IR::IROp_VShlI>(Context, CodeNode, IROp, ShiftKind::Left, "VShlI"); return;
  case IR::IROps::OP_VUSHRI: EmitVectorShiftImmediate<IR::IROp_VUShrI>(Context, CodeNode, IROp, ShiftKind::LogicalRight, "VUShrI"); return;
  case IR::IROps::OP_VSSHRI:
    EmitVectorShiftImmediate<IR::IROp_VSShrI>(Context, CodeNode, IROp, ShiftKind::ArithmeticRight, "VSShrI");
    return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
