// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper 64 bits", Operation);
  }

  void RequireSupportedVectorWidth(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit || Size == IR::OpSize::i256Bit,
            "Wasm64 {} supports only 64/128/256-bit vectors", Operation);
  }

  void EmitComparisonOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    // All comparisons here are lane-wise, so upper 64 bits of an MMX input
    // cannot affect low 64-bit lanes; ClearComparisonUpper64 clears output once.
    EmitFPRValue(Context.Function, Context.IR, Value);
  }

  void ClearComparisonUpper64(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
    if (Size == IR::OpSize::i64Bit) {
      // Equality comparisons produce all-ones in the unused high lanes too.
      EmitClearUpper64(Function, "ClearComparisonUpper64");
    }
  }

  IR::PhysicalRegister ComparisonOperandRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 vector operand must use an allocated FPR local", Operation);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} allocated FPR operand {} is out of range", Operation, Register.Reg);
    return Register;
  }

  void EmitComparisonOperandHalf(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, uint32_t Half,
                                 const char* Operation) {
    if (ConsumerSize != IR::OpSize::i256Bit) {
      Require(Half == 0, "Wasm64 {} requested a high half from a non-i256 vector", Operation);
      EmitComparisonOperand(Context, Value, ConsumerSize, Operation);
      return;
    }

    Require(Half < 2, "Wasm64 {} requested invalid i256 vector half {}", Operation, Half);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i256Bit,
              "Wasm64 {} i256 vector source must be 256 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    const IR::PhysicalRegister Register = ComparisonOperandRegister(Context.IR, Value, Operation);
    // FPR locals contain the low v128 half; the paired high local contains the
    // upper half. Keep each compare result on the Wasm stack until both halves
    // have been computed so destination/source aliases cannot clobber inputs.
    Context.Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
  }

  uint32_t VectorComparisonDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 allocated FPR comparison result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed FPR comparison result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector comparison result must use an allocated or "
                     "fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t VectorComparisonDestinationHighLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 i256 vector comparison result must use an allocated FPR local");
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 i256 vector comparison destination FPR {} is out of range", Destination.Reg);
    return HighLocalForRegister(Destination);
  }

  void ValidateI256Destination(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR local", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
  }

  bool IsDeadComparisonResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }

    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  void EmitComparisonResultStore(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize Size) {
    if (Size == IR::OpSize::i256Bit) {
      const uint32_t LowLocal = VectorComparisonDestinationLocal(CodeNode);
      const uint32_t HighLocal = VectorComparisonDestinationHighLocal(CodeNode);
      Context.Function.LocalSet(HighLocal);
      Context.Function.LocalSet(LowLocal);
      return;
    }
    Context.Function.LocalSet(VectorComparisonDestinationLocal(CodeNode));
  }

  uint32_t VectorComparisonElementBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8, "Wasm64 {} supports only 8/16/32/64-bit integer lanes (got {} bytes)",
            Operation, Bytes);
    return Bytes;
  }

  enum class ComparisonKind {
    Equal,
    SignedGreaterThan,
  };

  void EmitComparisonInstruction(CodeEmitter::FunctionEmitter& Function, uint32_t ElementBytes, ComparisonKind Kind, const char* Operation) {
    switch (ElementBytes) {
    case 1:
      if (Kind == ComparisonKind::SignedGreaterThan) {
        Function.I8x16GtS();
      } else {
        Function.I8x16Eq();
      }
      return;
    case 2:
      if (Kind == ComparisonKind::SignedGreaterThan) {
        Function.I16x8GtS();
      } else {
        Function.I16x8Eq();
      }
      return;
    case 4:
      if (Kind == ComparisonKind::SignedGreaterThan) {
        Function.I32x4GtS();
      } else {
        Function.I32x4Eq();
      }
      return;
    case 8:
      if (Kind == ComparisonKind::SignedGreaterThan) {
        Function.I64x2GtS();
      } else {
        Function.I64x2Eq();
      }
      return;
    default: Require(false, "unreachable Wasm64 {} lane size {}", Operation, ElementBytes); return;
    }
  }

  template<typename OpType>
  void EmitVectorComparison(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool GreaterThan) {
    const char* const Operation = GreaterThan ? "VCmpGT" : "VCmpEQ";
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t ElementBytes = VectorComparisonElementBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    if (IsDeadComparisonResult(CodeNode, Operation)) {
      return;
    }

    const bool SameOperand = !Op->Vector1.IsInvalid() && !Op->Vector2.IsInvalid() &&
                             Op->Vector1.ID().Value == Op->Vector2.ID().Value;
    if (SameOperand) {
      const auto EmitSelfMask = [&]() {
        Context.Function.I64Const(GreaterThan ? 0 : -1);
        Context.Function.I64x2Splat();
      };
      if (IROp->Size == IR::OpSize::i256Bit) {
        ValidateI256Destination(CodeNode, Operation);
        EmitSelfMask();
        EmitSelfMask();
        EmitComparisonResultStore(Context, CodeNode, IROp->Size);
        return;
      }
      EmitSelfMask();
      if (!GreaterThan) {
        ClearComparisonUpper64(Context.Function, IROp->Size);
      }
      EmitComparisonResultStore(Context, CodeNode, IROp->Size);
      return;
    }

    const ComparisonKind Kind = GreaterThan ? ComparisonKind::SignedGreaterThan : ComparisonKind::Equal;
    if (IROp->Size == IR::OpSize::i256Bit) {
      ValidateI256Destination(CodeNode, Operation);
      for (uint32_t Half = 0; Half < 2; ++Half) {
        EmitComparisonOperandHalf(Context, Op->Vector1, IROp->Size, Half, Operation);
        EmitComparisonOperandHalf(Context, Op->Vector2, IROp->Size, Half, Operation);
        EmitComparisonInstruction(Context.Function, ElementBytes, Kind, Operation);
      }
      EmitComparisonResultStore(Context, CodeNode, IROp->Size);
      return;
    }

    EmitComparisonOperandHalf(Context, Op->Vector1, IROp->Size, 0, Operation);
    EmitComparisonOperandHalf(Context, Op->Vector2, IROp->Size, 0, Operation);
    EmitComparisonInstruction(Context.Function, ElementBytes, Kind, Operation);

    ClearComparisonUpper64(Context.Function, IROp->Size);
    EmitComparisonResultStore(Context, CodeNode, IROp->Size);
  }

  enum class ZeroComparisonKind {
    Equal,
    SignedGreaterThan,
    SignedLessThan,
  };

  template<typename OpType>
  void EmitVectorComparisonWithZero(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, ZeroComparisonKind Kind,
                                    const char* Operation) {
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t ElementBytes = VectorComparisonElementBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    if (IsDeadComparisonResult(CodeNode, Operation)) {
      return;
    }

    if (IROp->Size == IR::OpSize::i256Bit) {
      ValidateI256Destination(CodeNode, Operation);
    }
    const auto EmitZeroVec = [&]() {
      Context.Function.I64Const(0);
      Context.Function.I64x2Splat();
    };
    const auto EmitHalf = [&](uint32_t Half) {
      if (Kind == ZeroComparisonKind::SignedLessThan) {
        // Wasm provides signed greater-than; zero > Vector implements Vector < 0.
        EmitZeroVec();
        EmitComparisonOperandHalf(Context, Op->Vector, IROp->Size, Half, Operation);
        EmitComparisonInstruction(Context.Function, ElementBytes, ComparisonKind::SignedGreaterThan, Operation);
      } else {
        EmitComparisonOperandHalf(Context, Op->Vector, IROp->Size, Half, Operation);
        EmitZeroVec();
        EmitComparisonInstruction(Context.Function, ElementBytes,
                                  Kind == ZeroComparisonKind::Equal ? ComparisonKind::Equal : ComparisonKind::SignedGreaterThan,
                                  Operation);
      }
    };

    if (IROp->Size == IR::OpSize::i256Bit) {
      EmitHalf(0);
      EmitHalf(1);
      EmitComparisonResultStore(Context, CodeNode, IROp->Size);
      return;
    }

    EmitHalf(0);
    ClearComparisonUpper64(Context.Function, IROp->Size);
    EmitComparisonResultStore(Context, CodeNode, IROp->Size);
  }
} // namespace

void EmitVectorCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VCMPEQ: EmitVectorComparison<IR::IROp_VCMPEQ>(Context, CodeNode, IROp, false); return;
  case IR::IROps::OP_VCMPGT: EmitVectorComparison<IR::IROp_VCMPGT>(Context, CodeNode, IROp, true); return;
  case IR::IROps::OP_VCMPEQZ:
    EmitVectorComparisonWithZero<IR::IROp_VCMPEQZ>(Context, CodeNode, IROp, ZeroComparisonKind::Equal, "VCmpEQZ");
    return;
  case IR::IROps::OP_VCMPGTZ:
    EmitVectorComparisonWithZero<IR::IROp_VCMPGTZ>(Context, CodeNode, IROp, ZeroComparisonKind::SignedGreaterThan, "VCmpGTZ");
    return;
  case IR::IROps::OP_VCMPLTZ:
    EmitVectorComparisonWithZero<IR::IROp_VCMPLTZ>(Context, CodeNode, IROp, ZeroComparisonKind::SignedLessThan, "VCmpLTZ");
    return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
