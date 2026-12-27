// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <FEXCore/Core/CoreState.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t MXCSRDAZBit = 6;
  constexpr uint32_t MXCSRIEBit = 0;
  constexpr uint32_t MXCSRDEBit = 1;

  enum class FloatPredicate {
    Less,
    Equal,
    Unordered,
  };

  void EmitScalarBits(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, uint32_t ElementBytes, uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Scalar);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar FCmp operand");
    if (ElementBytes == sizeof(float)) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    }
    Function.LocalSet(DestinationLocal);
  }

  void EmitScalarFloatValue(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    Function.LocalGet(BitsLocal);
    if (ElementBytes == sizeof(float)) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
  }

  void EmitScalarFloatPredicate(CodeEmitter::FunctionEmitter& Function, uint32_t Scalar1Local, uint32_t Scalar2Local, uint32_t ElementBytes,
                                FloatPredicate Predicate) {
    if (Predicate == FloatPredicate::Unordered) {
      // Wasm ne is true for NaN. A pair is unordered if either input is NaN.
      EmitScalarFloatValue(Function, Scalar1Local, ElementBytes);
      EmitScalarFloatValue(Function, Scalar1Local, ElementBytes);
      if (ElementBytes == sizeof(float)) {
        Function.F32Ne();
      } else {
        Function.F64Ne();
      }
      EmitScalarFloatValue(Function, Scalar2Local, ElementBytes);
      EmitScalarFloatValue(Function, Scalar2Local, ElementBytes);
      if (ElementBytes == sizeof(float)) {
        Function.F32Ne();
      } else {
        Function.F64Ne();
      }
      Function.I32Or();
      return;
    }

    EmitScalarFloatValue(Function, Scalar1Local, ElementBytes);
    EmitScalarFloatValue(Function, Scalar2Local, ElementBytes);
    if (ElementBytes == sizeof(float)) {
      if (Predicate == FloatPredicate::Less) {
        Function.F32Lt();
      } else {
        Function.F32Eq();
      }
    } else if (Predicate == FloatPredicate::Less) {
      Function.F64Lt();
    } else {
      Function.F64Eq();
    }
  }

  void EmitIsSubnormal(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t ExponentMask = ElementBytes == sizeof(float) ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = ElementBytes == sizeof(float) ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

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

  void EmitApplyDAZ(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t DAZLocal, uint32_t ElementBytes) {
    Function.LocalGet(DAZLocal);
    Function.I32WrapI64();
    EmitIsSubnormal(Function, BitsLocal, ElementBytes);
    Function.I32And();
    Function.If();
    Function.LocalGet(BitsLocal);
    Function.I64Const(ElementBytes == sizeof(float) ? 0x8000'0000ULL : 0x8000'0000'0000'0000ULL);
    Function.I64And();
    Function.LocalSet(BitsLocal);
    Function.End();
  }

  void EmitIsNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t ExponentMask = ElementBytes == sizeof(float) ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = ElementBytes == sizeof(float) ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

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

  void EmitIsSignalingNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t QuietBit = ElementBytes == sizeof(float) ? 0x0040'0000ULL : 0x0008'0000'0000'0000ULL;
    EmitIsNaN(Function, BitsLocal, ElementBytes);
    Function.LocalGet(BitsLocal);
    Function.I64Const(QuietBit);
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();
  }

  void EmitSetExceptionFlagIf(CodeEmitter::FunctionEmitter& Function, uint32_t FlagBit) {
    Function.If();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(FlagBit);
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
  }

  void EmitSSECompareExceptionFlags(LoweringContext& Context, const IR::IROp_FCmp* Op, uint32_t ElementBytes, bool SameOperand) {
    auto& Function = Context.Function;
    Function.I64Const(0);
    Function.LocalSet(WasmScratchLocal2);

    // COMISS/COMISD signal on either NaN. UCOMISS/UCOMISD signal only on an
    // sNaN. The x87 FCmp lowering never enters this path.
    if (Op->Signaling) {
      EmitIsNaN(Function, WasmScratchLocal0, ElementBytes);
      if (!SameOperand) {
        EmitIsNaN(Function, WasmScratchLocal1, ElementBytes);
        Function.I32Or();
      }
    } else {
      EmitIsSignalingNaN(Function, WasmScratchLocal0, ElementBytes);
      if (!SameOperand) {
        EmitIsSignalingNaN(Function, WasmScratchLocal1, ElementBytes);
        Function.I32Or();
      }
    }
    EmitSetExceptionFlagIf(Function, 1U << MXCSRIEBit);

    // Native COMI/UCOMI suppresses DE when either input is a NaN. DAZ also
    // suppresses DE and changes the denormal operand to its signed zero.
    EmitIsSubnormal(Function, WasmScratchLocal0, ElementBytes);
    if (!SameOperand) {
      EmitIsSubnormal(Function, WasmScratchLocal1, ElementBytes);
      Function.I32Or();
    }
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Eqz();
    Function.I32And();
    EmitIsNaN(Function, WasmScratchLocal0, ElementBytes);
    Function.I32Eqz();
    Function.I32And();
    if (!SameOperand) {
      EmitIsNaN(Function, WasmScratchLocal1, ElementBytes);
      Function.I32Eqz();
      Function.I32And();
    }
    EmitSetExceptionFlagIf(Function, 1U << MXCSRDEBit);

    // Record only this compare's new status before checking masks. The helper
    // checks these new bits for #XM and uses full MXCSR status for si_code.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for FCmp exception status");
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not merge MXCSR FCmp exception status");
    EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal2);
  }

  uint32_t ValidateFCmpElementSize(IR::OpSize ElementSize) {
    const uint32_t ElementBytes = static_cast<uint8_t>(ElementSize);
    Require(ElementBytes == sizeof(float) || ElementBytes == sizeof(double), "Wasm64 FCmp supports only f32/f64 inputs (got {} bytes)", ElementBytes);
    return ElementBytes;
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
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for FCmp fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitFCmp(LoweringContext& Context, IR::Ref CodeNode) {
    const auto* Op = Context.IR.GetOp<IR::IROp_FCmp>(CodeNode);
    const uint32_t ElementBytes = ValidateFCmpElementSize(Op->ElementSize);
    const bool SameOperand = IsSameOperand(Op->Scalar1, Op->Scalar2);
    auto& Function = Context.Function;

    // Fast path for NativeFloatMath FCmp (0 scratch locals, 0 i64<->float reinterprets):
    // ARM FCMP packed word: < = 0x80000000, == = 0x60000000, > = 0x20000000, unordered = 0x30000000.
    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      auto EmitLane0 = [&](IR::OrderedNodeWrapper Scalar) {
        EmitFPRValue(Function, Context.IR, Scalar);
        if (ElementBytes == sizeof(float)) {
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract f32 lane for FCmp");
        } else {
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract f64 lane for FCmp");
        }
      };
      if (SameOperand) {
        Function.I32Const(INT32_C(0x30000000));
        Function.I32Const(INT32_C(0x60000000));
        EmitLane0(Op->Scalar1);
        EmitLane0(Op->Scalar1);
        if (ElementBytes == sizeof(float)) {
          Function.F32Ne();
        } else {
          Function.F64Ne();
        }
        Function.Select();
      } else {
        Function.I32Const(static_cast<int32_t>(UINT32_C(0x80000000)));
        Function.I32Const(INT32_C(0x60000000));
        Function.I32Const(INT32_C(0x20000000));
        Function.I32Const(INT32_C(0x30000000));
        EmitLane0(Op->Scalar1);
        EmitLane0(Op->Scalar2);
        if (ElementBytes == sizeof(float)) {
          Function.F32Gt();
        } else {
          Function.F64Gt();
        }
        Function.Select();
        EmitLane0(Op->Scalar1);
        EmitLane0(Op->Scalar2);
        if (ElementBytes == sizeof(float)) {
          Function.F32Eq();
        } else {
          Function.F64Eq();
        }
        Function.Select();
        EmitLane0(Op->Scalar1);
        EmitLane0(Op->Scalar2);
        if (ElementBytes == sizeof(float)) {
          Function.F32Lt();
        } else {
          Function.F64Lt();
        }
        Function.Select();
      }
      Function.LocalSet(WasmNZCVLocal);
      return;
    }

    // Capture inputs before using scratch locals. Only COMI/UCOMI uses
    // MXCSR; reduced-precision x87 comparisons keep their raw operands.
    EmitScalarBits(Context, Op->Scalar1, ElementBytes, WasmScratchLocal0);
    if (!SameOperand) {
      EmitScalarBits(Context, Op->Scalar2, ElementBytes, WasmScratchLocal1);
    }
    if (Op->SSECompare && !(Context.SystemImports && Context.SystemImports->NativeFloatMath)) {
      EmitCheckDefaultMXCSR(Context);
      Function.IfLikely();
      Function.Else();
      // x86 comiss/ucomiss/comisd/ucomisd under MXCSR=0x9FC0 mask all exceptions and apply DAZ to inputs only.
      EmitCheckFtzDazMXCSR(Context);
      Function.IfLikely();
      Function.I64Const(1);
      Function.LocalSet(WasmForeignGenerationLocal);
      EmitApplyDAZ(Function, WasmScratchLocal0, WasmForeignGenerationLocal, ElementBytes);
      if (!SameOperand) {
        EmitApplyDAZ(Function, WasmScratchLocal1, WasmForeignGenerationLocal, ElementBytes);
      }
      Function.Else();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for FCmp DAZ");
      Function.I64Const(MXCSRDAZBit);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.LocalSet(WasmForeignGenerationLocal);

      EmitSSECompareExceptionFlags(Context, Op, ElementBytes, SameOperand);
      EmitApplyDAZ(Function, WasmScratchLocal0, WasmForeignGenerationLocal, ElementBytes);
      if (!SameOperand) {
        EmitApplyDAZ(Function, WasmScratchLocal1, WasmForeignGenerationLocal, ElementBytes);
      }
      Function.End();
      Function.End();
    }

    // Arm FCMP-compatible packed word: N=less, Z=equal, C=not-less, V=unordered.
    // These four outcomes are 1000 (less), 0110 (equal), 0010 (greater),
    // and 0011 (unordered), stored in bits 31..28 of the existing CPUState
    // compatibility field. SSE exception handling runs before this store so
    // an unmasked #XM leaves the prior compare flags intact.
    if (SameOperand) {
      // For x == x: Less=0, C=not-less=1; Unordered=(x != x), Equal=!Unordered.
      EmitScalarFloatValue(Function, WasmScratchLocal0, ElementBytes);
      EmitScalarFloatValue(Function, WasmScratchLocal0, ElementBytes);
      if (ElementBytes == sizeof(float)) {
        Function.F32Ne();
      } else {
        Function.F64Ne();
      }
      Function.I64ExtendI32U();
      Function.LocalSet(WasmScratchLocal2);

      // Equal = (Unordered == 0) << 30
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Eqz();
      Function.I64ExtendI32U();
      Function.I64Const(30);
      Function.I64Shl();

      // C = 1 << 29
      Function.I64Const(INT64_C(1) << 29);
      Function.I64Or();

      // V = Unordered << 28
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(28);
      Function.I64Shl();
      Function.I64Or();
    } else {
      EmitScalarFloatPredicate(Function, WasmScratchLocal0, WasmScratchLocal1, ElementBytes, FloatPredicate::Less);
      Function.I64ExtendI32U();
      Function.LocalSet(WasmScratchLocal2);

      // N = Less << 31
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(31);
      Function.I64Shl();

      // Z = Equal << 30
      EmitScalarFloatPredicate(Function, WasmScratchLocal0, WasmScratchLocal1, ElementBytes, FloatPredicate::Equal);
      Function.I64ExtendI32U();
      Function.I64Const(30);
      Function.I64Shl();
      Function.I64Or();

      // C = (!Less) << 29
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Eqz();
      Function.I64ExtendI32U();
      Function.I64Const(29);
      Function.I64Shl();
      Function.I64Or();

      // V = Unordered << 28
      EmitScalarFloatPredicate(Function, WasmScratchLocal0, WasmScratchLocal1, ElementBytes, FloatPredicate::Unordered);
      Function.I64ExtendI32U();
      Function.I64Const(28);
      Function.I64Shl();
      Function.I64Or();
    }
    Function.I32WrapI64();
    Function.LocalSet(WasmNZCVLocal);
  }

  void EmitPackedFlagBit(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Bit) {
    Function.LocalGet(SourceLocal);
    Function.I64Const(Bit);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
  }

  void EmitAXFlag(LoweringContext& Context) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmNZCVLocal);
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal0);

    // AXFlag converts the FCMP compatibility word while leaving raw x86 flag
    // locals untouched. The PF predicate is computed before this conversion.
    // N'=0, Z'=Z|V, C'=C&~V, V'=0.
    EmitPackedFlagBit(Function, WasmScratchLocal0, 30);
    EmitPackedFlagBit(Function, WasmScratchLocal0, 28);
    Function.I64Or();
    Function.I64Const(30);
    Function.I64Shl();

    EmitPackedFlagBit(Function, WasmScratchLocal0, 29);
    EmitPackedFlagBit(Function, WasmScratchLocal0, 28);
    Function.I64Eqz();
    Function.I64ExtendI32U();
    Function.I64And();
    Function.I64Const(29);
    Function.I64Shl();
    Function.I64Or();
    Function.I32WrapI64();
    Function.LocalSet(WasmNZCVLocal);
  }
} // namespace

void EmitFloatCondition(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_FCMP: EmitFCmp(Context, CodeNode); return;
  case IR::IROps::OP_AXFLAG: EmitAXFlag(Context); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
