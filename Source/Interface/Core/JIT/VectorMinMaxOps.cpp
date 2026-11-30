// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper 64 bits", Operation);
  }

  void EmitI64UnsignedCompareBias(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(std::numeric_limits<int64_t>::min());
    Function.I64x2Splat();
  }

  enum class MinMaxKind {
    UnsignedMin,
    UnsignedMax,
    SignedMin,
    SignedMax,
  };

  void RequireSupportedVectorWidth(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit || Size == IR::OpSize::i256Bit,
            "Wasm64 {} supports only 64/128/256-bit vectors", Operation);
  }

  void EmitMinMaxVectorOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(ConsumerSize == IR::OpSize::i64Bit, "Wasm64 {} has an unsupported vector consumer size", Operation);
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be typed 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize) * 8);
    }

    // All min/max operations are lane-wise, so upper 64 bits of an MMX input
    // cannot affect the low 64-bit lanes; output upper 64 bits are cleared once.
    EmitFPRValue(Context.Function, Context.IR, Value);
  }

  IR::PhysicalRegister MinMaxOperandRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 vector operand must use an allocated FPR local", Operation);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} allocated FPR operand {} is out of range", Operation, Register.Reg);
    return Register;
  }

  void EmitMinMaxVectorOperandHalf(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, uint32_t Half,
                                  const char* Operation) {
    if (ConsumerSize != IR::OpSize::i256Bit) {
      Require(Half == 0, "Wasm64 {} requested a high half from a non-i256 vector", Operation);
      EmitMinMaxVectorOperand(Context, Value, ConsumerSize, Operation);
      return;
    }

    Require(Half < 2, "Wasm64 {} requested invalid i256 vector half {}", Operation, Half);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i256Bit,
              "Wasm64 {} i256 vector source must be 256 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    const IR::PhysicalRegister Register = MinMaxOperandRegister(Context.IR, Value, Operation);
    Context.Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
  }

  uint32_t MinMaxDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector min/max "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void ValidateI256Destination(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR local", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
  }

  uint32_t MinMaxDestinationHighLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR local", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
    return HighLocalForRegister(Destination);
  }

  bool IsDeadMinMaxResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }

    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  void EmitSmallLaneMinMax(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, MinMaxKind Kind, const char* Operation) {
    switch (LaneBytes) {
    case 1:
      switch (Kind) {
      case MinMaxKind::UnsignedMin: Function.I8x16MinU(); return;
      case MinMaxKind::UnsignedMax: Function.I8x16MaxU(); return;
      case MinMaxKind::SignedMin: Function.I8x16MinS(); return;
      case MinMaxKind::SignedMax: Function.I8x16MaxS(); return;
      }
      break;
    case 2:
      switch (Kind) {
      case MinMaxKind::UnsignedMin: Function.I16x8MinU(); return;
      case MinMaxKind::UnsignedMax: Function.I16x8MaxU(); return;
      case MinMaxKind::SignedMin: Function.I16x8MinS(); return;
      case MinMaxKind::SignedMax: Function.I16x8MaxS(); return;
      }
      break;
    case 4:
      switch (Kind) {
      case MinMaxKind::UnsignedMin: Function.I32x4MinU(); return;
      case MinMaxKind::UnsignedMax: Function.I32x4MaxU(); return;
      case MinMaxKind::SignedMin: Function.I32x4MinS(); return;
      case MinMaxKind::SignedMax: Function.I32x4MaxS(); return;
      }
      break;
    default: Require(false, "Wasm64 {} does not support {}-byte lanes", Operation, LaneBytes); return;
    }

    Require(false, "Wasm64 {} has an invalid min/max operation", Operation);
  }

  template<typename OpType>
  void EmitI64LaneMinMax(LoweringContext& Context, const OpType* Op, IR::OpSize ConsumerSize, uint32_t Half, MinMaxKind Kind,
                         const char* Operation) {
    const bool IsMax = Kind == MinMaxKind::UnsignedMax || Kind == MinMaxKind::SignedMax;
    const bool IsUnsigned = Kind == MinMaxKind::UnsignedMin || Kind == MinMaxKind::UnsignedMax;

    // bitselect chooses its first input for set mask bits. Keep the original input lanes
    // underneath the separately computed comparison mask so the result preserves their bits.
    const auto TrueValue = IsMax ? Op->Vector1 : Op->Vector2;
    const auto FalseValue = IsMax ? Op->Vector2 : Op->Vector1;
    EmitMinMaxVectorOperandHalf(Context, TrueValue, ConsumerSize, Half, Operation);
    EmitMinMaxVectorOperandHalf(Context, FalseValue, ConsumerSize, Half, Operation);

    EmitMinMaxVectorOperandHalf(Context, Op->Vector1, ConsumerSize, Half, Operation);
    if (IsUnsigned) {
      EmitI64UnsignedCompareBias(Context.Function);
      Context.Function.V128Xor();
    }
    EmitMinMaxVectorOperandHalf(Context, Op->Vector2, ConsumerSize, Half, Operation);
    if (IsUnsigned) {
      EmitI64UnsignedCompareBias(Context.Function);
      Context.Function.V128Xor();
    }
    Context.Function.I64x2GtS();
    Context.Function.V128Bitselect();
  }

  template<typename OpType>
  void EmitVectorMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, MinMaxKind Kind, const char* Operation) {
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t LaneBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(LaneBytes == 1 || LaneBytes == 2 || LaneBytes == 4 || LaneBytes == 8,
            "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bytes)", Operation, LaneBytes);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    if (IsDeadMinMaxResult(CodeNode, Operation)) {
      return;
    }

    const bool SameOperand = !Op->Vector1.IsInvalid() && !Op->Vector2.IsInvalid() &&
                             Op->Vector1.ID().Value == Op->Vector2.ID().Value;
    if (SameOperand) {
      if (IROp->Size == IR::OpSize::i256Bit) {
        ValidateI256Destination(CodeNode, Operation);
        const IR::PhysicalRegister SrcReg = MinMaxOperandRegister(Context.IR, Op->Vector1, Operation);
        const uint32_t LowLocal = MinMaxDestinationLocal(CodeNode);
        const uint32_t HighLocal = MinMaxDestinationHighLocal(CodeNode, Operation);
        if (LocalForRegister(SrcReg) != LowLocal) {
          Context.Function.LocalGet(LocalForRegister(SrcReg));
          Context.Function.LocalSet(LowLocal);
        }
        if (HighLocalForRegister(SrcReg) != HighLocal) {
          Context.Function.LocalGet(HighLocalForRegister(SrcReg));
          Context.Function.LocalSet(HighLocal);
        }
        return;
      }
      const uint32_t DestLocal = MinMaxDestinationLocal(CodeNode);
      if (IROp->Size == IR::OpSize::i128Bit) {
        const IR::PhysicalRegister SrcReg =
          Op->Vector1.IsImmediate() ? IR::PhysicalRegister(Op->Vector1) : IR::PhysicalRegister(Context.IR.GetNode(Op->Vector1));
        const bool ValidSourceSize =
          Op->Vector1.IsImmediate() || Context.IR.GetOp<IR::IROp_Header>(Op->Vector1)->Size == IR::OpSize::i128Bit;
        if (ValidSourceSize && (SrcReg.AsRegClass() == IR::RegClass::FPR || SrcReg.AsRegClass() == IR::RegClass::FPRFixed) &&
            LocalForRegister(SrcReg) == DestLocal) {
          return;
        }
      }
      EmitMinMaxVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
      if (IROp->Size == IR::OpSize::i64Bit) {
        EmitClearUpper64(Context.Function, Operation);
      }
      Context.Function.LocalSet(DestLocal);
      return;
    }

    if (IROp->Size == IR::OpSize::i256Bit) {
      ValidateI256Destination(CodeNode, Operation);
      for (uint32_t Half = 0; Half < 2; ++Half) {
        if (LaneBytes == 8) {
          EmitI64LaneMinMax(Context, Op, IROp->Size, Half, Kind, Operation);
        } else {
          EmitMinMaxVectorOperandHalf(Context, Op->Vector1, IROp->Size, Half, Operation);
          EmitMinMaxVectorOperandHalf(Context, Op->Vector2, IROp->Size, Half, Operation);
          EmitSmallLaneMinMax(Context.Function, LaneBytes, Kind, Operation);
        }
      }
      const uint32_t LowLocal = MinMaxDestinationLocal(CodeNode);
      const uint32_t HighLocal = MinMaxDestinationHighLocal(CodeNode, Operation);
      Context.Function.LocalSet(HighLocal);
      Context.Function.LocalSet(LowLocal);
      return;
    }

    if (LaneBytes == 8) {
      EmitI64LaneMinMax(Context, Op, IROp->Size, 0, Kind, Operation);
    } else {
      EmitMinMaxVectorOperandHalf(Context, Op->Vector1, IROp->Size, 0, Operation);
      EmitMinMaxVectorOperandHalf(Context, Op->Vector2, IROp->Size, 0, Operation);
      EmitSmallLaneMinMax(Context.Function, LaneBytes, Kind, Operation);
    }
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitClearUpper64(Context.Function, Operation);
    }
    Context.Function.LocalSet(MinMaxDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUMIN: EmitVectorMinMax<IR::IROp_VUMin>(Context, CodeNode, IROp, MinMaxKind::UnsignedMin, "VUMin"); return;
  case IR::IROps::OP_VUMAX: EmitVectorMinMax<IR::IROp_VUMax>(Context, CodeNode, IROp, MinMaxKind::UnsignedMax, "VUMax"); return;
  case IR::IROps::OP_VSMIN: EmitVectorMinMax<IR::IROp_VSMin>(Context, CodeNode, IROp, MinMaxKind::SignedMin, "VSMin"); return;
  case IR::IROps::OP_VSMAX: EmitVectorMinMax<IR::IROp_VSMax>(Context, CodeNode, IROp, MinMaxKind::SignedMax, "VSMax"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
