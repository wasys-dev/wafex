// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  enum class VariableShiftKind {
    Left,
    LogicalRight,
    ArithmeticRight,
  };

  uint32_t LaneBitWidth(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(ElementSize);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64, "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bits)", Operation, Width);
    return Width;
  }

  uint32_t RegisterBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 64 || Width == 128 || Width == 256,
            "Wasm64 {} supports only 64/128/256-bit vector values (got {} bits)", Operation, Width);
    return Width;
  }

  void ValidateVectorOperand(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, IR::OpSize RegisterSize, const char* Operation,
                             const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (Value.IsImmediate()) {
      if (RegisterSize == IR::OpSize::i256Bit) {
        const IR::PhysicalRegister Register(Value);
        Require(Register.AsRegClass() == IR::RegClass::FPR,
                "Wasm64 {} {} i256 source must use an allocated FPR pair", Operation, OperandName);
        Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} {} i256 source FPR {} is out of range", Operation, OperandName,
                Register.Reg);
      }
      return;
    }

    const auto OperandSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
    const uint32_t OperandBits = IR::OpSizeAsBits(OperandSize);
    const uint32_t RegisterBits = IR::OpSizeAsBits(RegisterSize);
    Require((OperandBits == 64 || OperandBits == 128 || OperandBits == 256) && OperandBits >= RegisterBits &&
              (RegisterBits == 256 || OperandBits <= 128),
            "Wasm64 {} {} operand size {} cannot supply a {}-bit vector", Operation, OperandName, OperandBits, RegisterBits);
  }

  uint32_t VariableShiftDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} result FPR {} is out of range", Operation, Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 {} result fixed FPR {} is out of range", Operation, Destination.Reg);
    } else {
      Require(false, "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    }
    return LocalForRegister(Destination);
  }

  uint32_t VariableShiftDestinationHighLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 result FPR {} is out of range", Operation, Destination.Reg);
    return HighLocalForRegister(Destination);
  }

  void EmitVectorOperandHalf(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                             IR::OpSize RegisterSize, uint32_t Half, uint32_t DestinationLocal, const char* Operation,
                             const char* OperandName) {
    if (RegisterSize != IR::OpSize::i256Bit) {
      Require(Half == 0, "Wasm64 {} requested high half of a non-i256 {} operand", Operation, OperandName);
      EmitFPRValue(Function, IR, Value);
      Function.LocalSet(DestinationLocal);
      return;
    }

    Require(Half < 2, "Wasm64 {} requested invalid i256 {} half {}", Operation, OperandName, Half);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 {} operand must use an allocated FPR pair", Operation, OperandName);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} i256 {} operand FPR {} is out of range", Operation, OperandName,
            Register.Reg);
    Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
    Function.LocalSet(DestinationLocal);
  }

  void EmitExtractUnsignedLane(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t LaneWidth, uint8_t Lane,
                               const char* Operation, const char* OperandName) {
    Function.LocalGet(VectorLocal);
    switch (LaneWidth) {
    case 8: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 {} could not extract {} byte lane {}", Operation, OperandName, Lane); break;
    case 16: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 {} could not extract {} word lane {}", Operation, OperandName, Lane); break;
    case 32: Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract {} dword lane {}", Operation, OperandName, Lane); break;
    case 64: Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract {} qword lane {}", Operation, OperandName, Lane); return;
    default: Require(false, "unreachable Wasm64 {} lane width {}", Operation, LaneWidth); return;
    }
    Function.I64ExtendI32U();
  }

  void EmitSignedDataLane(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t LaneWidth, uint8_t Lane,
                          const char* Operation) {
    EmitExtractUnsignedLane(Function, VectorLocal, LaneWidth, Lane, Operation, "data");
    if (LaneWidth < 64) {
      const int64_t ExtendShift = static_cast<int64_t>(64 - LaneWidth);
      Function.I64Const(ExtendShift);
      Function.I64Shl();
      Function.I64Const(ExtendShift);
      Function.I64ShrS();
    }
  }

  void EmitLaneShift(CodeEmitter::FunctionEmitter& Function, uint32_t LaneWidth, VariableShiftKind Kind) {
    if (Kind == VariableShiftKind::Left) {
      Function.I64Shl();
    } else if (Kind == VariableShiftKind::LogicalRight) {
      Function.I64ShrU();
    } else {
      Function.I64ShrS();
    }
    if (LaneWidth < 64) {
      Function.I64Const(static_cast<int64_t>((uint64_t {1} << LaneWidth) - 1));
      Function.I64And();
    }
  }

  void EmitNormalLaneResult(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t ShiftVectorLocal,
                            uint32_t LaneWidth, uint8_t Lane, VariableShiftKind Kind, const char* Operation) {
    if (Kind == VariableShiftKind::ArithmeticRight) {
      EmitSignedDataLane(Function, VectorLocal, LaneWidth, Lane, Operation);
    } else {
      EmitExtractUnsignedLane(Function, VectorLocal, LaneWidth, Lane, Operation, "data");
    }
    EmitExtractUnsignedLane(Function, ShiftVectorLocal, LaneWidth, Lane, Operation, "shift-count");
    EmitLaneShift(Function, LaneWidth, Kind);
  }

  void EmitCountAtLeast(CodeEmitter::FunctionEmitter& Function, uint32_t ShiftVectorLocal, uint32_t LaneWidth, uint8_t Lane,
                        uint32_t Threshold, const char* Operation) {
    EmitExtractUnsignedLane(Function, ShiftVectorLocal, LaneWidth, Lane, Operation, "shift-count");
    Function.I64Const(Threshold);
    Function.I64GeU();
  }

  template<typename OpType>
  void EmitVariableShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, VariableShiftKind Kind, const char* Operation) {
    const uint32_t RegisterBits = RegisterBitWidth(IROp->Size, Operation);
    const uint32_t ElementBits = LaneBitWidth(IROp->ElementSize, Operation);
    Require(RegisterBits % ElementBits == 0, "Wasm64 {} element width {} does not divide vector width {}", Operation, ElementBits, RegisterBits);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->Vector, IROp->Size, Operation, "data");
    ValidateVectorOperand(Context.IR, Op->ShiftVector, IROp->Size, Operation, "shift-count");

    const bool IsI256 = IROp->Size == IR::OpSize::i256Bit;
    const uint32_t HalfCount = IsI256 ? 2 : 1;
    const uint32_t HalfBits = IsI256 ? 128 : RegisterBits;
    const uint32_t LaneCount = HalfBits / ElementBits;
    const uint32_t DestinationLowLocal = VariableShiftDestinationLocal(CodeNode, Operation);
    uint32_t DestinationHighLocal = 0;
    if (IsI256) {
      const IR::PhysicalRegister Destination(CodeNode);
      Require(Destination.AsRegClass() == IR::RegClass::FPR,
              "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
      DestinationHighLocal = VariableShiftDestinationHighLocal(CodeNode, Operation);
    }

    // Keep the source halves in scratch locals, then put both computed result
    // halves on the Wasm stack before storing either destination half. This
    // preserves source/destination aliases across the full i256 operation.
    for (uint32_t Half = 0; Half < HalfCount; ++Half) {
      EmitVectorOperandHalf(Context.Function, Context.IR, Op->Vector, IROp->Size, Half, WasmSystemVectorLocal, Operation, "data");
      EmitVectorOperandHalf(Context.Function, Context.IR, Op->ShiftVector, IROp->Size, Half, WasmSecondaryVectorLocal, Operation,
                            "shift-count");
      Context.Function.V128Const(ZeroVector);

      for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
        const auto LaneIndex = static_cast<uint8_t>(Lane);
        if (Op->RangeCheck) {
          if (Kind == VariableShiftKind::ArithmeticRight) {
            // RangeCheck follows x86 variable-shift semantics: unsigned counts at
            // or above width-1 select the sign-fill result.
            EmitSignedDataLane(Context.Function, WasmSystemVectorLocal, ElementBits, LaneIndex, Operation);
            Context.Function.I64Const(static_cast<int64_t>(ElementBits - 1));
            Context.Function.I64ShrS();
            EmitNormalLaneResult(Context.Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, ElementBits, LaneIndex, Kind,
                                 Operation);
            EmitCountAtLeast(Context.Function, WasmSecondaryVectorLocal, ElementBits, LaneIndex, ElementBits - 1, Operation);
            Context.Function.Select();
          } else {
            // Left and logical-right shifts return zero when the unsigned count
            // reaches the lane width.
            Context.Function.I64Const(0);
            EmitNormalLaneResult(Context.Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, ElementBits, LaneIndex, Kind,
                                 Operation);
            EmitCountAtLeast(Context.Function, WasmSecondaryVectorLocal, ElementBits, LaneIndex, ElementBits, Operation);
            Context.Function.Select();
          }
        } else {
          // Unchecked IR callers are responsible for keeping counts below the
          // lane width. Existing callers build bounded sign-bit counts or mask
          // 64-bit EXTRQ/INSERTQ counts to 0..63. Thus Wasm's modulo behavior is
          // equivalent on this path; out-of-range counts are not defined here.
          EmitNormalLaneResult(Context.Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, ElementBits, LaneIndex, Kind,
                               Operation);
        }

        if (ElementBits < 64) {
          Context.Function.I32WrapI64();
        }
        switch (ElementBits) {
        case 8:
          Require(Context.Function.I8x16ReplaceLane(LaneIndex), "Wasm64 {} could not replace byte lane {}", Operation, LaneIndex);
          break;
        case 16:
          Require(Context.Function.I16x8ReplaceLane(LaneIndex), "Wasm64 {} could not replace word lane {}", Operation, LaneIndex);
          break;
        case 32:
          Require(Context.Function.I32x4ReplaceLane(LaneIndex), "Wasm64 {} could not replace dword lane {}", Operation, LaneIndex);
          break;
        case 64:
          Require(Context.Function.I64x2ReplaceLane(LaneIndex), "Wasm64 {} could not replace qword lane {}", Operation, LaneIndex);
          break;
        default: Require(false, "unreachable Wasm64 {} lane width {}", Operation, ElementBits); return;
        }
      }
    }

    if (IsI256) {
      Context.Function.LocalSet(DestinationHighLocal);
      Context.Function.LocalSet(DestinationLowLocal);
    } else {
      Context.Function.LocalSet(DestinationLowLocal);
    }
  }
} // namespace

void EmitVectorVariableShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUSHL: EmitVariableShift<IR::IROp_VUShl>(Context, CodeNode, IROp, VariableShiftKind::Left, "VUShl"); return;
  case IR::IROps::OP_VUSHR: EmitVariableShift<IR::IROp_VUShr>(Context, CodeNode, IROp, VariableShiftKind::LogicalRight, "VUShr"); return;
  case IR::IROps::OP_VSSHR: EmitVariableShift<IR::IROp_VSShr>(Context, CodeNode, IROp, VariableShiftKind::ArithmeticRight, "VSShr"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
