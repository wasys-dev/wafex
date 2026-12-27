// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t MXCSRDAZBit = 6;
  constexpr uint32_t MXCSRDEBit = 1;
  constexpr uint32_t MXCSRIEBit = 0;

  bool IsDeadScalarFloatCompareResult(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 VFCMPScalarInsert has an unallocated live result");
    return true;
  }

  uint32_t ScalarFloatCompareDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 scalar float compare FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 scalar float compare fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 scalar float compare result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarBits(LoweringContext& Context, IR::OrderedNodeWrapper Vector, bool IsF32, uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Vector);
    if (IsF32) {
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract scalar f32 compare input bits");
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 compare input bits");
    }
    Function.LocalSet(DestinationLocal);
  }

  void EmitScalarFloatValue(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    Function.LocalGet(BitsLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
  }

  void EmitIsSubnormal(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
    const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);

    Function.LocalGet(BitsLocal);
    Function.I64Const(ExponentMask);
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(BitsLocal);
    Function.I64Const(FractionMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
  }

  void EmitIsNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
    const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);

    Function.LocalGet(BitsLocal);
    Function.I64Const(ExponentMask);
    Function.I64And();
    Function.I64Const(ExponentMask);
    Function.I64Eq();
    Function.LocalGet(BitsLocal);
    Function.I64Const(FractionMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
  }

  void EmitIsSignalingNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t QuietBit = IsF32 ? UINT64_C(0x00400000) : UINT64_C(0x0008000000000000);
    EmitIsNaN(Function, BitsLocal, IsF32);
    Function.LocalGet(BitsLocal);
    Function.I64Const(QuietBit);
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();
  }

  void EmitApplyDAZ(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t SignMask = IsF32 ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I32WrapI64();
    EmitIsSubnormal(Function, BitsLocal, IsF32);
    Function.I32And();
    Function.If();
    Function.LocalGet(BitsLocal);
    Function.I64Const(SignMask);
    Function.I64And();
    Function.LocalSet(BitsLocal);
    Function.End();
  }

  void EmitSetCompareFlagIf(CodeEmitter::FunctionEmitter& Function, uint32_t ConditionFlag) {
    Function.If();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(ConditionFlag);
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
  }

  void EmitCompareExceptionFlags(LoweringContext& Context, const IR::IROp_VFCMPScalarInsert* Op, bool IsF32, bool SameOperand) {
    auto& Function = Context.Function;
    Function.I64Const(0);
    Function.LocalSet(WasmScratchLocal2);

    // A denormal operand raises DE unless DAZ is enabled. A NaN operand
    // suppresses DE for these scalar comparisons.
    EmitIsSubnormal(Function, WasmScratchLocal0, IsF32);
    if (!SameOperand) {
      EmitIsSubnormal(Function, WasmScratchLocal1, IsF32);
      Function.I32Or();
    }
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Eqz();
    Function.I32And();
    EmitIsNaN(Function, WasmScratchLocal0, IsF32);
    Function.I32Eqz();
    Function.I32And();
    if (!SameOperand) {
      EmitIsNaN(Function, WasmScratchLocal1, IsF32);
      Function.I32Eqz();
      Function.I32And();
    }
    EmitSetCompareFlagIf(Function, 1U << MXCSRDEBit);

    // Quiet predicates raise IE only for an sNaN. Signaling predicates raise
    // IE for either qNaN or sNaN; the IR preserves this distinction explicitly.
    if (Op->Signaling) {
      EmitIsNaN(Function, WasmScratchLocal0, IsF32);
      if (!SameOperand) {
        EmitIsNaN(Function, WasmScratchLocal1, IsF32);
        Function.I32Or();
      }
    } else {
      EmitIsSignalingNaN(Function, WasmScratchLocal0, IsF32);
      if (!SameOperand) {
        EmitIsSignalingNaN(Function, WasmScratchLocal1, IsF32);
        Function.I32Or();
      }
    }
    EmitSetCompareFlagIf(Function, 1U << MXCSRIEBit);
  }

  void EmitMergeCompareFlags(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR while merging scalar compare flags");
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not merge scalar compare flags into MXCSR");
  }

  void EmitScalarFloatPredicate(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal1, uint32_t BitsLocal2, IR::FloatCompareOp Compare,
                                bool IsF32, bool SameOperand) {
    if (SameOperand) {
      switch (Compare) {
      case IR::FloatCompareOp::LT:
        Function.I32Const(0);
        return;
      case IR::FloatCompareOp::EQ:
      case IR::FloatCompareOp::LE:
      case IR::FloatCompareOp::ORD:
        EmitScalarFloatValue(Function, BitsLocal1, IsF32);
        EmitScalarFloatValue(Function, BitsLocal1, IsF32);
        if (IsF32) Function.F32Eq();
        else Function.F64Eq();
        return;
      case IR::FloatCompareOp::UNO:
      case IR::FloatCompareOp::NEQ:
        EmitScalarFloatValue(Function, BitsLocal1, IsF32);
        EmitScalarFloatValue(Function, BitsLocal1, IsF32);
        if (IsF32) Function.F32Ne();
        else Function.F64Ne();
        return;
      default:
        Require(false, "Wasm64 scalar {} compare received unsupported predicate {}", IsF32 ? "f32" : "f64", static_cast<uint8_t>(Compare));
        return;
      }
    }

    switch (Compare) {
    case IR::FloatCompareOp::EQ:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Eq();
      else Function.F64Eq();
      return;
    case IR::FloatCompareOp::LT:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Lt();
      else Function.F64Lt();
      return;
    case IR::FloatCompareOp::LE:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Le();
      else Function.F64Le();
      return;
    case IR::FloatCompareOp::UNO:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      if (IsF32) Function.F32Ne();
      else Function.F64Ne();
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Ne();
      else Function.F64Ne();
      Function.I32Or();
      return;
    case IR::FloatCompareOp::NEQ:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Ne();
      else Function.F64Ne();
      return;
    case IR::FloatCompareOp::ORD:
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      EmitScalarFloatValue(Function, BitsLocal1, IsF32);
      if (IsF32) Function.F32Eq();
      else Function.F64Eq();
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      EmitScalarFloatValue(Function, BitsLocal2, IsF32);
      if (IsF32) Function.F32Eq();
      else Function.F64Eq();
      Function.I32And();
      return;
    default: Require(false, "Wasm64 scalar {} compare received unsupported predicate {}", IsF32 ? "f32" : "f64", static_cast<uint8_t>(Compare)); return;
    }
  }
  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32Eq();
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float compare fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }
} // namespace

void EmitScalarFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float compare currently supports only 128-bit vectors (got {} bits)",
          static_cast<uint8_t>(IROp->Size) * 8);

  const auto* Op = Context.IR.GetOp<IR::IROp_VFCMPScalarInsert>(CodeNode);
  const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
  Require(IsF32 || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 scalar float compare supports only f32/f64 elements (got {} bits)",
          static_cast<uint8_t>(IROp->ElementSize) * 8);

  auto& Function = Context.Function;
  if (Context.SystemImports && Context.SystemImports->NativeFloatMath && IsDeadScalarFloatCompareResult(CodeNode)) {
    return;
  }

  const bool SameOperand = IsSameOperand(Op->Vector1, Op->Vector2);
  EmitScalarBits(Context, Op->Vector1, IsF32, WasmScratchLocal0);
  if (!SameOperand) {
    EmitScalarBits(Context, Op->Vector2, IsF32, WasmScratchLocal1);
  }

  if (!(Context.SystemImports && Context.SystemImports->NativeFloatMath)) {
    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    Function.Else();
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!IsDeadScalarFloatCompareResult(CodeNode)) {
      Function.I64Const(1);
      Function.LocalSet(WasmForeignGenerationLocal);
      EmitApplyDAZ(Function, WasmScratchLocal0, IsF32);
      if (!SameOperand) {
        EmitApplyDAZ(Function, WasmScratchLocal1, IsF32);
      }
    }
    Function.Else();
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for scalar compare DAZ");
    Function.I64Const(MXCSRDAZBit);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.LocalSet(WasmForeignGenerationLocal);

    EmitCompareExceptionFlags(Context, Op, IsF32, SameOperand);
    EmitMergeCompareFlags(Function);
    EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal2);

    if (!IsDeadScalarFloatCompareResult(CodeNode)) {
      EmitApplyDAZ(Function, WasmScratchLocal0, IsF32);
      if (!SameOperand) {
        EmitApplyDAZ(Function, WasmScratchLocal1, IsF32);
      }
    }
    Function.End();
    Function.End();

    if (IsDeadScalarFloatCompareResult(CodeNode)) {
      return;
    }
  }

  EmitFPRValue(Function, Context.IR, Op->Vector1);
  if (IsF32) {
    if (SameOperand && Op->Op == IR::FloatCompareOp::LT) {
      Function.I32Const(0);
    } else {
      Function.I32Const(0);
      EmitScalarFloatPredicate(Function, WasmScratchLocal0, WasmScratchLocal1, Op->Op, true, SameOperand);
      Function.I32Sub();
    }
    Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 comparison mask");
  } else {
    if (SameOperand && Op->Op == IR::FloatCompareOp::LT) {
      Function.I64Const(0);
    } else {
      Function.I64Const(0);
      EmitScalarFloatPredicate(Function, WasmScratchLocal0, WasmScratchLocal1, Op->Op, false, SameOperand);
      Function.I64ExtendI32U();
      Function.I64Sub();
    }
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 comparison mask");
  }
  Function.LocalSet(ScalarFloatCompareDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
