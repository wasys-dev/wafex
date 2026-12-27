// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ExecutionFPControl.h"
#include "Interface/Core/Helpers/SSEHalf.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t F16ToF32Direction = static_cast<uint32_t>(FEXCore::CPU::WasmSSEHalfDirection::F16ToF32);

  uint32_t VectorFloatWidenHighDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 VFCVTL2 has an invalid destination register");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 VFCVTL2 destination FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 VFCVTL2 fixed destination FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 VFCVTL2 result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t RequireSSEHalfConvertImport(LoweringContext& Context) {
    Require(Context.SystemImports != nullptr, "Wasm64 VFCVTL2 f16 conversion has no system import table");
    Require(Context.SystemImports->SSEHalfConvert.has_value(), "Wasm64 VFCVTL2 f16 conversion has no SSE half-conversion import");
    return *Context.SystemImports->SSEHalfConvert;
  }

  void EmitHalfConversionRoundingMode(CodeEmitter::FunctionEmitter& Function) {
    EmitGetExecutionFPControl(Function);
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitFilterHalfConversionFlags(CodeEmitter::FunctionEmitter& Function) {
    // Packed lane flags are selected by MXCSR's IE, DE, ZE, OE, UE, PE order.
    for (uint32_t Priority = 0; Priority < 5; ++Priority) {
      const uint64_t HigherOrEqualFlags = (uint64_t {1} << (Priority + 1)) - 1;
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(0x3fU << 7);
      Function.I64And();
      Function.I64Const(7);
      Function.I64ShrU();
      Function.I64Const(0x3f);
      Function.I64Xor();
      Function.I64And();
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.End();
    }
  }

  void EmitHalfConversionLane(LoweringContext& Context, uint32_t Import, uint8_t SourceLane, uint8_t DestinationLane) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(F16ToF32Direction));
    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I16x8ExtractLaneU(SourceLane), "Wasm64 could not extract VFCVTL2 f16 lane {}", SourceLane);
    Function.I64ExtendI32U();
    Context.CallImport(Import);
    Function.LocalSet(WasmMemoryVectorLocal);

    // The helper ORs this lane's status into MXCSR. Restore the instruction's
    // original state between lanes and aggregate only new flags locally.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not restore MXCSR between VFCVTL2 f16 lanes");

    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract VFCVTL2 f16 result");
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract VFCVTL2 f16 flags");
    Function.LocalSet(WasmForeignGenerationLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);

    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Require(Function.I32x4ReplaceLane(DestinationLane), "Wasm64 could not insert VFCVTL2 f32 lane {}", DestinationLane);
    Function.LocalSet(WasmSecondaryVectorLocal);
  }

  void EmitCommitHalfConversionFlags(LoweringContext& Context) {
    auto& Function = Context.Function;
    EmitFilterHalfConversionFlags(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not commit VFCVTL2 f16 MXCSR flags");
    EmitSSEConversionExceptionIf(Context, WasmArithmeticResultLocal);
  }

  void EmitF32ToF64High(LoweringContext& Context, const IR::IROp_VFCVTL2* Op, uint32_t DestLocal) {
    auto& Function = Context.Function;

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      EmitFPRValue(Function, Context.IR, Op->Vector);
      EmitFPRValue(Function, Context.IR, Op->Vector);
      Require(Function.I8x16Shuffle(std::array<uint8_t, 16> {
                8, 9, 10, 11, 12, 13, 14, 15,
                0, 1, 2, 3, 4, 5, 6, 7}),
              "Wasm64 could not shuffle high f32 lanes for VFCVTL2");
      Function.F64x2PromoteLowF32x4();
      Function.LocalSet(DestLocal);
      return;
    }

    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I8x16Shuffle(std::array<uint8_t, 16> {
              8, 9, 10, 11, 12, 13, 14, 15,
              0, 1, 2, 3, 4, 5, 6, 7}),
            "Wasm64 could not shuffle high f32 lanes for VFCVTL2");
    Function.LocalSet(WasmSystemVectorLocal);

    if (Context.FastMem != nullptr) {
      // Preserve exact v1.9.33 sticky IE/DE semantics for VFCVTL2 while
      // outlining the full cold conversion body into VectorF32ToF64Slow.
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.I32Const(2);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::VectorF32ToF64Slow, 0u);
      Function.LocalSet(WasmSecondaryVectorLocal);
      EmitSSEStoredFaultExitIf(Context);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalSet(DestLocal);
      return;
    }

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR DAZ for VFCVTL2 f32 conversion");
    Function.I64Const(6);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.V128Const(std::array<uint8_t, 16> {});
    Function.LocalSet(WasmSecondaryVectorLocal);

    for (uint8_t Lane = 0; Lane < 2; ++Lane) {
      EmitSSEConvertF32ToF64Lane(Function, Lane);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmScratchLocal2);
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not insert VFCVTL2 f64 lane {}", Lane);
      Function.LocalSet(WasmSecondaryVectorLocal);
    }

    EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalSet(DestLocal);
  }

  void EmitF16ToF32High(LoweringContext& Context, const IR::IROp_VFCVTL2* Op) {
    auto& Function = Context.Function;
    const uint32_t Import = RequireSSEHalfConvertImport(Context);

    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitHalfConversionRoundingMode(Function);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before VFCVTL2 f16 conversion");
    Function.LocalSet(WasmScratchLocal2);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.V128Const(std::array<uint8_t, 16> {});
    Function.LocalSet(WasmSecondaryVectorLocal);

    for (uint8_t Lane = 0; Lane < 4; ++Lane) {
      EmitHalfConversionLane(Context, Import, Lane + 4, Lane);
    }

    EmitCommitHalfConversionFlags(Context);
    Function.LocalGet(WasmSecondaryVectorLocal);
  }

  void ValidateSourceVector(LoweringContext& Context, const IR::IROp_VFCVTL2* Op) {
    Require(!Op->Vector.IsInvalid(), "Wasm64 VFCVTL2 source vector is invalid");
    const uint32_t SourceBytes = Op->Vector.IsImmediate()
                                   ? 16
                                   : static_cast<uint8_t>(Context.IR.GetOp<IR::IROp_Header>(Op->Vector)->Size);
    Require(SourceBytes == 16, "Wasm64 VFCVTL2 requires a 128-bit source vector (got {} bytes)", SourceBytes);
  }
} // namespace

void EmitVectorFloatWidenHigh(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VFCVTL2 supports only 128-bit results (got {} bits)",
          static_cast<uint8_t>(IROp->Size) * 8);
  const auto* Op = Context.IR.GetOp<IR::IROp_VFCVTL2>(CodeNode);
  ValidateSourceVector(Context, Op);

  const uint32_t DestLocal = VectorFloatWidenHighDestinationLocal(CodeNode);
  if (IROp->ElementSize == IR::OpSize::i64Bit) {
    EmitF32ToF64High(Context, Op, DestLocal);
    return;
  } else if (IROp->ElementSize == IR::OpSize::i32Bit) {
    EmitF16ToF32High(Context, Op);
  } else {
    Require(false, "Wasm64 VFCVTL2 supports only f32->f64 or f16->f32 (got output lane width {} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8);
  }

  Context.Function.LocalSet(DestLocal);
}
} // namespace FEXCore::CPU::Wasm64
