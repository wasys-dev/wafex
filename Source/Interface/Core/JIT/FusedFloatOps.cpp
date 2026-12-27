// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SSEFMA.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr std::array<uint8_t, 16> ZeroVector {};
  constexpr std::array<uint8_t, 16> F32x4SignMaskVector {
    0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80,
  };
  constexpr std::array<uint8_t, 16> F64x2SignMaskVector {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
  };

  uint32_t FusedFloatDestinationLocal(IR::Ref CodeNode);

  void EmitNativeFusedPacked(LoweringContext& Context, IR::Ref CodeNode, WasmSSEFMAOperation Operation, bool IsF32,
                             IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, IR::OrderedNodeWrapper Addend,
                             bool DeadResult) {
    if (DeadResult) {
      return;
    }
    auto& Function = Context.Function;
    auto EmitMul = [&]() {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
      if (IsF32) {
        Function.F32x4Mul();
      } else {
        Function.F64x2Mul();
      }
    };
    auto EmitAdd = [&]() {
      if (IsF32) {
        Function.F32x4Add();
      } else {
        Function.F64x2Add();
      }
    };
    auto EmitSub = [&]() {
      if (IsF32) {
        Function.F32x4Sub();
      } else {
        Function.F64x2Sub();
      }
    };
    switch (Operation) {
    case WasmSSEFMAOperation::MultiplyAdd:
      EmitMul();
      EmitVectorValue(Function, Context.IR, Addend, Context.GuestEntry);
      EmitAdd();
      break;
    case WasmSSEFMAOperation::MultiplySubtract:
      EmitMul();
      EmitVectorValue(Function, Context.IR, Addend, Context.GuestEntry);
      EmitSub();
      break;
    case WasmSSEFMAOperation::NegatedMultiplyAdd:
      EmitVectorValue(Function, Context.IR, Addend, Context.GuestEntry);
      EmitMul();
      EmitSub();
      break;
    case WasmSSEFMAOperation::NegatedMultiplySubtract:
      // Compute (-0.0 - Addend) - (Vector1 * Vector2) to match scalar
      // EmitNativeFusedScalarInsert and IEEE-754 fma(-a, b, -c) signed zeros.
      Function.V128Const(IsF32 ? F32x4SignMaskVector : F64x2SignMaskVector);
      EmitVectorValue(Function, Context.IR, Addend, Context.GuestEntry);
      EmitSub();
      EmitMul();
      EmitSub();
      break;
    }
    Function.LocalSet(FusedFloatDestinationLocal(CodeNode));
  }

  void EmitNativeFusedScalarInsert(LoweringContext& Context, IR::Ref CodeNode, WasmSSEFMAOperation Operation, bool IsF32,
                                   IR::OrderedNodeWrapper Upper, IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2,
                                   IR::OrderedNodeWrapper Addend, bool DeadResult) {
    if (DeadResult) {
      return;
    }
    auto& Function = Context.Function;
    auto EmitLane = [&](IR::OrderedNodeWrapper Value) {
      EmitFPRValue(Function, Context.IR, Value);
      if (IsF32) {
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract native scalar f32 FMA operand");
      } else {
        Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract native scalar f64 FMA operand");
      }
    };
    auto EmitMul = [&]() {
      EmitLane(Vector1);
      EmitLane(Vector2);
      if (IsF32) {
        Function.F32Mul();
      } else {
        Function.F64Mul();
      }
    };
    auto EmitAdd = [&]() {
      if (IsF32) {
        Function.F32Add();
      } else {
        Function.F64Add();
      }
    };
    auto EmitSub = [&]() {
      if (IsF32) {
        Function.F32Sub();
      } else {
        Function.F64Sub();
      }
    };
    EmitVectorValue(Function, Context.IR, Upper, Context.GuestEntry);
    switch (Operation) {
    case WasmSSEFMAOperation::MultiplyAdd:
      EmitMul();
      EmitLane(Addend);
      EmitAdd();
      break;
    case WasmSSEFMAOperation::MultiplySubtract:
      EmitMul();
      EmitLane(Addend);
      EmitSub();
      break;
    case WasmSSEFMAOperation::NegatedMultiplyAdd:
      EmitLane(Addend);
      EmitMul();
      EmitSub();
      break;
    case WasmSSEFMAOperation::NegatedMultiplySubtract:
      if (IsF32) {
        Function.F32Const(-0.0f);
      } else {
        Function.F64Const(-0.0);
      }
      EmitLane(Addend);
      EmitSub();
      EmitMul();
      EmitSub();
      break;
    }
    if (IsF32) {
      Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert native scalar f32 FMA result");
    } else {
      Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert native scalar f64 FMA result");
    }
    Function.LocalSet(FusedFloatDestinationLocal(CodeNode));
  }

  bool IsDeadFusedFloatResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t FusedFloatDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 fused float FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fused float fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 fused float result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  bool IsF32Element(IR::OpSize ElementSize) {
    if (ElementSize == IR::OpSize::i32Bit) {
      return true;
    }
    Require(ElementSize == IR::OpSize::i64Bit, "Wasm64 fused float operations support only f32/f64 elements (got {} bits)",
            static_cast<uint8_t>(ElementSize) * 8);
    return false;
  }

  WasmSSEFMAOperation FusedOperation(IR::IROps Opcode) {
    switch (Opcode) {
    case IR::IROps::OP_VFMLA:
    case IR::IROps::OP_VFMLASCALARINSERT: return WasmSSEFMAOperation::MultiplyAdd;
    case IR::IROps::OP_VFMLS:
    case IR::IROps::OP_VFMLSSCALARINSERT: return WasmSSEFMAOperation::MultiplySubtract;
    case IR::IROps::OP_VFNMLA:
    case IR::IROps::OP_VFNMLASCALARINSERT: return WasmSSEFMAOperation::NegatedMultiplyAdd;
    case IR::IROps::OP_VFNMLS:
    case IR::IROps::OP_VFNMLSSCALARINSERT: return WasmSSEFMAOperation::NegatedMultiplySubtract;
    default:
      Require(false, "Wasm64 fused float lowering received unexpected opcode {}", static_cast<uint32_t>(Opcode));
      return WasmSSEFMAOperation::MultiplyAdd;
    }
  }

  uint32_t RequireSSEFMAImport(LoweringContext& Context, bool IsF32) {
    Require(Context.SystemImports != nullptr, "Wasm64 fused float arithmetic has no system import table");
    const auto& Import = IsF32 ? Context.SystemImports->SSEFMA32 : Context.SystemImports->SSEFMA64;
    Require(Import.has_value(), "Wasm64 fused {} arithmetic has no SSE FMA runtime import", IsF32 ? "f32" : "f64");
    return *Import;
  }

  void EmitFusedOperandBits(LoweringContext& Context, IR::OrderedNodeWrapper Value, bool IsF32, uint32_t Lane) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Value);
    if (IsF32) {
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract fused f32 operand lane {}", Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract fused f64 operand lane {}", Lane);
    }
  }

  void EmitRuntimeFMA(LoweringContext& Context, uint32_t Import, WasmSSEFMAOperation Operation, bool IsF32, uint32_t Lane,
                      IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, IR::OrderedNodeWrapper Addend, bool DeadResult) {
    auto& Function = Context.Function;

    // WafexSSEFMA32/64 is a pure numeric leaf: it only reads/updates MXCSR
    // status and stack-local soft-float state. It does not allocate, poll,
    // dispatch callbacks, or alter guest registers, so no foreign-call
    // materialization/generation protocol is needed here.
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    EmitFusedOperandBits(Context, Vector1, IsF32, Lane);
    EmitFusedOperandBits(Context, Vector2, IsF32, Lane);
    EmitFusedOperandBits(Context, Addend, IsF32, Lane);
    Context.CallImport(Import);
    Function.LocalSet(WasmSecondaryVectorLocal);

    // Restore the initial status before the next packed lane. The helper's
    // result tuple keeps the value in lane 0 and this lane's new flags in lane 1.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not restore MXCSR between FMA lanes");

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract SSE FMA flags");
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);

    if (!DeadResult) {
      // Leave the lane result on the Wasm operand stack above the v128 accumulator.
      Function.LocalGet(WasmSecondaryVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract SSE FMA result bits");
      if (IsF32) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert fused f32 result lane {}", Lane);
      } else {
        Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert fused f64 result lane {}", Lane);
      }
    }
  }

  void EmitFilterFusedFlagsByInstructionPriority(CodeEmitter::FunctionEmitter& Function,
                                                 uint32_t InitialMxcsrLocal = WasmScratchLocal2,
                                                 uint32_t FlagsLocal = WasmArithmeticResultLocal,
                                                 uint32_t TmpLocal = WasmScratchLocal0) {
    // Only unmasked operand exceptions (IE, DE) discard lower-priority new
    // flags across all lanes. Unmasked OE/UE preserve PE and cross-lane result
    // flags (matching Intel x86-64 FMA3). Existing sticky status is preserved
    // when the filtered flags are committed below.
    Function.LocalGet(FlagsLocal);
    Function.LocalGet(InitialMxcsrLocal);
    Function.I64Const(0x3fU << 7);
    Function.I64And();
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(0x3f);
    Function.I64Xor();
    Function.I64And();
    Function.LocalSet(TmpLocal);

    for (uint32_t Priority = 0; Priority < 2; ++Priority) {
      const uint64_t HigherOrEqualFlags = (uint64_t {1} << (Priority + 1)) - 1;
      Function.LocalGet(TmpLocal);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.LocalGet(FlagsLocal);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.LocalSet(FlagsLocal);
      Function.End();
    }
  }

  void EmitFusedStatusAndException(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmArithmeticResultLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::FusedFloatCommitStatus, 0u);
      EmitSSEStoredFaultExitIf(Context);
      return;
    }
    EmitFilterFusedFlagsByInstructionPriority(Function);

    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not commit packed FMA MXCSR flags");
    EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);
  }

  void EmitFusedPacked(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                       IR::OrderedNodeWrapper Vector2, IR::OrderedNodeWrapper Addend) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 fused float operations support only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    const bool IsF32 = IsF32Element(IROp->ElementSize);
    const WasmSSEFMAOperation Operation = FusedOperation(IROp->Op);
    const bool DeadResult = IsDeadFusedFloatResult(CodeNode, IR::GetName(IROp->Op));
    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      EmitNativeFusedPacked(Context, CodeNode, Operation, IsF32, Vector1, Vector2, Addend, DeadResult);
      return;
    }
    const uint32_t Import = RequireSSEFMAImport(Context, IsF32);
    auto& Function = Context.Function;

    // Build the result directly on the Wasm operand stack, then hold it in
    // WasmSystemVectorLocal across the exception check so post-RA aliases stay safe.
    if (!DeadResult) {
      Function.V128Const(ZeroVector);
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before packed FMA");
    Function.LocalSet(WasmScratchLocal2);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    const uint32_t LaneCount = IsF32 ? 4 : 2;
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitRuntimeFMA(Context, Import, Operation, IsF32, Lane, Vector1, Vector2, Addend, DeadResult);
    }
    if (!DeadResult) {
      Function.LocalSet(WasmSystemVectorLocal);
    }

    EmitFusedStatusAndException(Context);
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(FusedFloatDestinationLocal(CodeNode));
    }
  }

  void EmitFusedScalarInsert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Upper,
                             IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, IR::OrderedNodeWrapper Addend) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 fused scalar-insert operations support only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    const bool IsF32 = IsF32Element(IROp->ElementSize);
    const WasmSSEFMAOperation Operation = FusedOperation(IROp->Op);
    const bool DeadResult = IsDeadFusedFloatResult(CodeNode, IR::GetName(IROp->Op));
    // Arm scalar FMA must round once. Separate Wasm multiply and add
    // instructions lose the residual used by libm for range reduction.
    const bool Arm64 = Context.SystemImports != nullptr && Context.SystemImports->IsArm64Guest;
    // The standalone direct-flat ELF probe has no numerical helper imports.
    // Only its explicitly relaxed profile can use Wasm relaxed SIMD. Preserve
    // the exact runtime path when the helper is present, including ExternalMM.
    if (Arm64 && Context.SystemImports->DirectFlatGuestMemory && Context.SystemImports->NativeFloatMath &&
        Context.SystemImports->UseRelaxedFma && !(IsF32 ? Context.SystemImports->SSEFMA32 : Context.SystemImports->SSEFMA64)) {
      if (DeadResult) return;
      auto& Fn = Context.Function;
      EmitVectorValue(Fn, Context.IR, Upper, Context.GuestEntry);
      EmitFPRValue(Fn, Context.IR, Vector1);
      EmitFPRValue(Fn, Context.IR, Vector2);
      EmitFPRValue(Fn, Context.IR, Addend);
      if (Operation == WasmSSEFMAOperation::MultiplySubtract || Operation == WasmSSEFMAOperation::NegatedMultiplySubtract) {
        Fn.V128Const(IsF32 ? F32x4SignMaskVector : F64x2SignMaskVector);
        Fn.V128Xor();
      }
      const bool NegateProduct = Operation == WasmSSEFMAOperation::NegatedMultiplyAdd ||
                                 Operation == WasmSSEFMAOperation::NegatedMultiplySubtract;
      if (IsF32) {
        if (NegateProduct) Fn.F32x4RelaxedNmadd();
        else Fn.F32x4RelaxedMadd();
        Require(Fn.F32x4ExtractLane(0) && Fn.F32x4ReplaceLane(0), "Wasm could not insert relaxed scalar f32 result");
      } else {
        if (NegateProduct) Fn.F64x2RelaxedNmadd();
        else Fn.F64x2RelaxedMadd();
        Require(Fn.F64x2ExtractLane(0) && Fn.F64x2ReplaceLane(0), "Wasm could not insert relaxed scalar f64 result");
      }
      Fn.LocalSet(FusedFloatDestinationLocal(CodeNode));
      return;
    }
    if (!Arm64 && Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      EmitNativeFusedScalarInsert(Context, CodeNode, Operation, IsF32, Upper, Vector1, Vector2, Addend, DeadResult);
      return;
    }
    const uint32_t Import = RequireSSEFMAImport(Context, IsF32);
    auto& Function = Context.Function;

    // Snapshot Upper on the stack for the preserved lanes. The helper is a pure
    // leaf, and the destination remains untouched until exception delivery succeeds.
    if (!DeadResult) {
      EmitVectorValue(Function, Context.IR, Upper, Context.GuestEntry);
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before scalar FMA");
    Function.LocalSet(WasmScratchLocal2);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    EmitRuntimeFMA(Context, Import, Operation, IsF32, 0, Vector1, Vector2, Addend, DeadResult);
    if (!DeadResult) {
      Function.LocalSet(WasmSystemVectorLocal);
    }

    // EmitRuntimeFMA restores the host-side MXCSR snapshot. Arm guests
    // must not deliver x86 SSE exceptions or commit their sticky flags.
    if (!Arm64) {
      EmitFusedStatusAndException(Context);
    }
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(FusedFloatDestinationLocal(CodeNode));
    }
  }
} // namespace

void EmitFusedFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFMLA: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMLA>(CodeNode);
    EmitFusedPacked(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFMLS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMLS>(CodeNode);
    EmitFusedPacked(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFNMLA: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFNMLA>(CodeNode);
    EmitFusedPacked(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFNMLS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFNMLS>(CodeNode);
    EmitFusedPacked(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFMLASCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMLAScalarInsert>(CodeNode);
    EmitFusedScalarInsert(Context, CodeNode, IROp, Op->Upper, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFMLSSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMLSScalarInsert>(CodeNode);
    EmitFusedScalarInsert(Context, CodeNode, IROp, Op->Upper, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFNMLASCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFNMLAScalarInsert>(CodeNode);
    EmitFusedScalarInsert(Context, CodeNode, IROp, Op->Upper, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  case IR::IROps::OP_VFNMLSSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFNMLSScalarInsert>(CodeNode);
    EmitFusedScalarInsert(Context, CodeNode, IROp, Op->Upper, Op->Vector1, Op->Vector2, Op->Addend);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildFusedFloatCommitStatusHelper(bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  Type.Results = {};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I64},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, InitialMxcsr = 1, Flags = 2;
  constexpr uint32_t Tmp = 3, MxTmp = 4, UnmTmp = 5, PendTmp = 6, FaultTmp = 7;

  EmitFilterFusedFlagsByInstructionPriority(Fn, InitialMxcsr, Flags, Tmp);
  Fn.LocalGet(State);
  Fn.LocalGet(InitialMxcsr);
  Fn.LocalGet(Flags);
  Fn.I64Or();
  Require(Fn.I64Store32(MXCSROffset, 2), "Wasm64 FMA commit helper could not store MXCSR");
  EmitSSECheckAndStoreFault(Fn, State, Flags, MxTmp, UnmTmp, PendTmp, FaultTmp, false);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
