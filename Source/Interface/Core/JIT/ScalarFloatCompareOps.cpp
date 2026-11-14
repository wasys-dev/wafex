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
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar compare input bits");
    if (IsF32) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    }
    Function.LocalSet(DestinationLocal);
  }

  void EmitScalarF32Value(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal) {
    Function.LocalGet(BitsLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
  }

  void EmitScalarF64Value(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal) {
    Function.LocalGet(BitsLocal);
    Function.F64ReinterpretI64();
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
    Function.I64ExtendI32U();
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
    EmitIsSubnormal(Function, BitsLocal, IsF32);
    Function.I64And();
    Function.I32WrapI64();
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

  void EmitCompareExceptionFlags(LoweringContext& Context, const IR::IROp_VFCMPScalarInsert* Op, bool IsF32) {
    auto& Function = Context.Function;
    Function.I64Const(0);
    Function.LocalSet(WasmScratchLocal2);

    // A denormal operand raises DE unless DAZ is enabled. A NaN operand
    // suppresses DE for these scalar comparisons.
    EmitIsSubnormal(Function, WasmScratchLocal0, IsF32);
    EmitIsSubnormal(Function, WasmScratchLocal1, IsF32);
    Function.I64Or();
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Eqz();
    Function.I64ExtendI32U();
    Function.I64And();
    EmitIsNaN(Function, WasmScratchLocal0, IsF32);
    Function.I32Eqz();
    Function.I64ExtendI32U();
    Function.I64And();
    EmitIsNaN(Function, WasmScratchLocal1, IsF32);
    Function.I32Eqz();
    Function.I64ExtendI32U();
    Function.I64And();
    Function.I32WrapI64();
    EmitSetCompareFlagIf(Function, 1U << MXCSRDEBit);

    // Quiet predicates raise IE only for an sNaN. Signaling predicates raise
    // IE for either qNaN or sNaN; the IR preserves this distinction explicitly.
    if (Op->Signaling) {
      EmitIsNaN(Function, WasmScratchLocal0, IsF32);
      EmitIsNaN(Function, WasmScratchLocal1, IsF32);
    } else {
      EmitIsSignalingNaN(Function, WasmScratchLocal0, IsF32);
      EmitIsSignalingNaN(Function, WasmScratchLocal1, IsF32);
    }
    Function.I32Or();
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

  void EmitScalarF32Predicate(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal1, uint32_t BitsLocal2, IR::FloatCompareOp Compare) {
    switch (Compare) {
    case IR::FloatCompareOp::EQ:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Eq();
      return;
    case IR::FloatCompareOp::LT:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Lt();
      return;
    case IR::FloatCompareOp::LE:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Le();
      return;
    case IR::FloatCompareOp::UNO:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal1);
      Function.F32Ne();
      EmitScalarF32Value(Function, BitsLocal2);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Ne();
      Function.I32Or();
      return;
    case IR::FloatCompareOp::NEQ:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Ne();
      return;
    case IR::FloatCompareOp::ORD:
      EmitScalarF32Value(Function, BitsLocal1);
      EmitScalarF32Value(Function, BitsLocal1);
      Function.F32Eq();
      EmitScalarF32Value(Function, BitsLocal2);
      EmitScalarF32Value(Function, BitsLocal2);
      Function.F32Eq();
      Function.I32And();
      return;
    default: Require(false, "Wasm64 scalar f32 compare received unsupported predicate {}", static_cast<uint8_t>(Compare)); return;
    }
  }

  void EmitScalarF64Predicate(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal1, uint32_t BitsLocal2, IR::FloatCompareOp Compare) {
    switch (Compare) {
    case IR::FloatCompareOp::EQ:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Eq();
      return;
    case IR::FloatCompareOp::LT:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Lt();
      return;
    case IR::FloatCompareOp::LE:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Le();
      return;
    case IR::FloatCompareOp::UNO:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal1);
      Function.F64Ne();
      EmitScalarF64Value(Function, BitsLocal2);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Ne();
      Function.I32Or();
      return;
    case IR::FloatCompareOp::NEQ:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Ne();
      return;
    case IR::FloatCompareOp::ORD:
      EmitScalarF64Value(Function, BitsLocal1);
      EmitScalarF64Value(Function, BitsLocal1);
      Function.F64Eq();
      EmitScalarF64Value(Function, BitsLocal2);
      EmitScalarF64Value(Function, BitsLocal2);
      Function.F64Eq();
      Function.I32And();
      return;
    default: Require(false, "Wasm64 scalar f64 compare received unsupported predicate {}", static_cast<uint8_t>(Compare)); return;
    }
  }
} // namespace

void EmitScalarFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float compare currently supports only 128-bit vectors (got {} bits)",
          static_cast<uint8_t>(IROp->Size) * 8);

  const auto* Op = Context.IR.GetOp<IR::IROp_VFCMPScalarInsert>(CodeNode);
  const uint32_t DestinationLocal = ScalarFloatCompareDestinationLocal(CodeNode);
  const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
  Require(IsF32 || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 scalar float compare supports only f32/f64 elements (got {} bits)",
          static_cast<uint8_t>(IROp->ElementSize) * 8);

  auto& Function = Context.Function;
  EmitFPRValue(Function, Context.IR, Op->Vector1);
  Function.LocalSet(WasmSystemVectorLocal);

  EmitScalarBits(Context, Op->Vector1, IsF32, WasmScratchLocal0);
  EmitScalarBits(Context, Op->Vector2, IsF32, WasmScratchLocal1);

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for scalar compare DAZ");
  Function.I64Const(MXCSRDAZBit);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64And();
  Function.LocalSet(WasmForeignGenerationLocal);

  EmitCompareExceptionFlags(Context, Op, IsF32);
  EmitMergeCompareFlags(Function);
  EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal2);

  EmitApplyDAZ(Function, WasmScratchLocal0, IsF32);
  EmitApplyDAZ(Function, WasmScratchLocal1, IsF32);

  Function.LocalGet(WasmSystemVectorLocal);
  if (IsF32) {
    Function.I32Const(0);
    EmitScalarF32Predicate(Function, WasmScratchLocal0, WasmScratchLocal1, Op->Op);
    Function.I32Sub();
    Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 comparison mask");
  } else {
    Function.I64Const(0);
    EmitScalarF64Predicate(Function, WasmScratchLocal0, WasmScratchLocal1, Op->Op);
    Function.I64ExtendI32U();
    Function.I64Sub();
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 comparison mask");
  }
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
