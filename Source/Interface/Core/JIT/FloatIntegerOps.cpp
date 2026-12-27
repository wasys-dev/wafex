// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  bool IsDeadFloatIntegerResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t FloatIntegerDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::GPR) {
      Require(Destination.Reg < WasmGPRLocalCount, "Wasm64 float-to-integer GPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::GPRFixed) {
      Require(Destination.Reg < GuestFixedRegisterCount, "Wasm64 float-to-integer fixed GPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 float-to-integer result must use an allocated or fixed GPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarBitsValue(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, IR::OpSize SourceSize) {
    Function.LocalGet(BitsLocal);
    if (SourceSize == IR::OpSize::i32Bit) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
  }

  // The input is snapshotted before the destination is written, then MXCSR.DAZ
  // converts a subnormal source to signed zero without changing its sign bit.
  void EmitApplyDAZFromMXCSR(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize, bool LoadMXCSR) {
    if (LoadMXCSR) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR while applying DAZ");
    } else {
      Function.LocalGet(WasmScratchLocal1);
    }
    Function.I64Const(1 << 6);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();

    const uint64_t ExponentMask = SourceSize == IR::OpSize::i32Bit ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
    const uint64_t MantissaMask = SourceSize == IR::OpSize::i32Bit ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
    const uint64_t SignMask = SourceSize == IR::OpSize::i32Bit ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(ExponentMask);
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(MantissaMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(SignMask);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal0);
    Function.End();

    Function.End();
  }

  void EmitSnapshotScalarBits(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize, bool LoadMXCSR = true) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Scalar);
    if (SourceSize == IR::OpSize::i32Bit) {
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not snapshot a scalar f32 float-to-integer input");
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not snapshot a scalar f64 float-to-integer input");
    }
    Function.LocalSet(WasmScratchLocal0);
    EmitApplyDAZFromMXCSR(Function, SourceSize, LoadMXCSR);
  }

  void EmitFloatInRange(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, IR::OpSize SourceSize,
                          IR::OpSize DestinationSize, bool ApplyTrunc) {
    if (SourceSize == IR::OpSize::i32Bit) {
      const float Minimum = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(-0x1p31) : static_cast<float>(-0x1p63);
      const float MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(0x1p31) : static_cast<float>(0x1p63);

      // Wasm floating comparisons are false for NaN, so unordered inputs select
      // the signed-indefinite result without entering a trapping conversion.
      EmitScalarBitsValue(Function, BitsLocal, SourceSize);
      if (ApplyTrunc) {
        Function.F32Trunc();
      }
      Function.F32Const(Minimum);
      Function.F32Ge();
      EmitScalarBitsValue(Function, BitsLocal, SourceSize);
      if (ApplyTrunc) {
        Function.F32Trunc();
      }
      Function.F32Const(MaximumExclusive);
      Function.F32Lt();
      Function.I32And();
      return;
    }

    const double Minimum = DestinationSize == IR::OpSize::i32Bit ? -0x1p31 : -0x1p63;
    const double MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? 0x1p31 : 0x1p63;

    EmitScalarBitsValue(Function, BitsLocal, SourceSize);
    if (ApplyTrunc) {
      Function.F64Trunc();
    }
    Function.F64Const(Minimum);
    Function.F64Ge();
    EmitScalarBitsValue(Function, BitsLocal, SourceSize);
    if (ApplyTrunc) {
      Function.F64Trunc();
    }
    Function.F64Const(MaximumExclusive);
    Function.F64Lt();
    Function.I32And();
  }

  void EmitTruncatingFloatToSignedInteger(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize, IR::OpSize DestinationSize) {
    if (DestinationSize == IR::OpSize::i32Bit) {
      if (SourceSize == IR::OpSize::i32Bit) {
        Function.I32TruncF32S();
      } else {
        Function.I32TruncF64S();
      }
      // x86 32-bit GPR writes zero-extend into the 64-bit guest register.
      Function.I64ExtendI32U();
    } else if (SourceSize == IR::OpSize::i32Bit) {
      Function.I64TruncF32S();
    } else {
      Function.I64TruncF64S();
    }
  }

  void EmitConversionFromLocal(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, IR::OpSize SourceSize,
                               IR::OpSize DestinationSize) {
    EmitScalarBitsValue(Function, BitsLocal, SourceSize);
    EmitTruncatingFloatToSignedInteger(Function, SourceSize, DestinationSize);
  }

  void EmitSignedIndefinite(CodeEmitter::FunctionEmitter& Function, IR::OpSize DestinationSize) {
    if (DestinationSize == IR::OpSize::i32Bit) {
      // The x86 i32 indefinite is zero-extended into the Wasm i64 local.
      Function.I64Const(INT64_C(0x80000000));
    } else {
      Function.I64Const(std::numeric_limits<int64_t>::min());
    }
  }

  void EmitOrStickyMXCSRFlag(CodeEmitter::FunctionEmitter& Function, uint32_t Flag) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR while setting float-to-integer exception");
    Function.I64Const(Flag);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not set MXCSR float-to-integer exception");
  }

  void EmitSetStickyMXCSRFlag(CodeEmitter::FunctionEmitter& Function, uint32_t Flag) {
    Function.I64Const(Flag);
    Function.LocalSet(WasmForeignGenerationLocal);
    EmitOrStickyMXCSRFlag(Function, Flag);
  }

  void EmitHasFractionalBits(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize) {
    EmitScalarBitsValue(Function, WasmScratchLocal0, SourceSize);
    EmitScalarBitsValue(Function, WasmScratchLocal0, SourceSize);
    if (SourceSize == IR::OpSize::i32Bit) {
      Function.F32Trunc();
      Function.F32Eq();
    } else {
      Function.F64Trunc();
      Function.F64Eq();
    }
    Function.I32Eqz();
  }

  void EmitRoundToBits(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize, IR::RoundMode Mode) {
    EmitScalarBitsValue(Function, WasmScratchLocal0, SourceSize);
    if (SourceSize == IR::OpSize::i32Bit) {
      switch (Mode) {
      case IR::RoundMode::Nearest: Function.F32Nearest(); break;
      case IR::RoundMode::NegInfinity: Function.F32Floor(); break;
      case IR::RoundMode::PosInfinity: Function.F32Ceil(); break;
      case IR::RoundMode::TowardsZero: Function.F32Trunc(); break;
      default: Require(false, "Wasm64 scalar f32 CVT has invalid static round mode {}", static_cast<uint32_t>(Mode)); break;
      }
      Function.I32ReinterpretF32();
      Function.I64ExtendI32U();
    } else {
      switch (Mode) {
      case IR::RoundMode::Nearest: Function.F64Nearest(); break;
      case IR::RoundMode::NegInfinity: Function.F64Floor(); break;
      case IR::RoundMode::PosInfinity: Function.F64Ceil(); break;
      case IR::RoundMode::TowardsZero: Function.F64Trunc(); break;
      default: Require(false, "Wasm64 scalar f64 CVT has invalid static round mode {}", static_cast<uint32_t>(Mode)); break;
      }
      Function.I64ReinterpretF64();
    }
    Function.LocalSet(WasmScratchLocal2);
  }

  void EmitHostRoundedScalar(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize) {
    auto& Function = Context.Function;
    // Load MXCSR once into WasmScratchLocal1 for both DAZ and RC extraction.
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for float-to-integer conversion");
    Function.LocalSet(WasmScratchLocal1);
    EmitSnapshotScalarBits(Context, Scalar, SourceSize, false);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);

    // Default to Nearest (mode 0); only enter non-nearest branches when RC != 0.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Eqz();
    Function.If();
    EmitRoundToBits(Function, SourceSize, IR::RoundMode::Nearest);
    Function.Else();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(1);
    Function.I64Eq();
    Function.If();
    EmitRoundToBits(Function, SourceSize, IR::RoundMode::NegInfinity);
    Function.Else();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(2);
    Function.I64Eq();
    Function.If();
    EmitRoundToBits(Function, SourceSize, IR::RoundMode::PosInfinity);
    Function.Else();
    EmitRoundToBits(Function, SourceSize, IR::RoundMode::TowardsZero);
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitCommitFloatToGPR(LoweringContext& Context, bool DeadResult, uint32_t DestinationLocal) {
    EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
    if (!DeadResult) {
      Context.Function.LocalGet(WasmArithmeticResultLocal);
      Context.Function.LocalSet(DestinationLocal);
    }
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    // Every subnormal has |x| << 0.5, so under RNE/RTZ with masked exceptions MXCSR 0x9FC0 is bit-exact identical to 0x1F80.
    EmitCheckDefaultOrFtzDazMXCSR(Context);
  }

  void EmitSnapshotRawScalarBits(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Scalar);
    if (SourceSize == IR::OpSize::i32Bit) {
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not snapshot a scalar f32 float-to-integer input");
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not snapshot a scalar f64 float-to-integer input");
    }
    Function.LocalSet(WasmScratchLocal0);
  }

  void EmitRoundedFloatToGPR(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize, IR::OpSize DestinationSize,
                             bool DeadResult, uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitSnapshotRawScalarBits(Context, Scalar, SourceSize);
        EmitRoundToBits(Function, SourceSize, IR::RoundMode::Nearest);
        EmitFloatInRange(Function, WasmScratchLocal2, SourceSize, DestinationSize, false);
        Function.If();
        EmitConversionFromLocal(Function, WasmScratchLocal2, SourceSize, DestinationSize);
        Function.LocalSet(DestinationLocal);
        Function.Else();
        EmitSignedIndefinite(Function, DestinationSize);
        Function.LocalSet(DestinationLocal);
        Function.End();
      }
      return;
    }
    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    // Exceptions are masked under 0x1F80/0x9FC0, so skip #XM delivery while still
    // applying DAZ (for 0x9FC0) and updating sticky MXCSR.PE/IE.
    EmitSnapshotScalarBits(Context, Scalar, SourceSize);
    EmitRoundToBits(Function, SourceSize, IR::RoundMode::Nearest);
    EmitFloatInRange(Function, WasmScratchLocal2, SourceSize, DestinationSize, false);
    Function.If();
    if (!DeadResult) {
      EmitConversionFromLocal(Function, WasmScratchLocal2, SourceSize, DestinationSize);
      Function.LocalSet(DestinationLocal);
    }
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    Function.If();
    EmitOrStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();
    Function.Else();
    if (!DeadResult) {
      EmitSignedIndefinite(Function, DestinationSize);
      Function.LocalSet(DestinationLocal);
    }
    EmitOrStickyMXCSRFlag(Function, 1); // MXCSR.IE; invalid does not add PE.
    Function.End();
    Function.Else();

    EmitHostRoundedScalar(Context, Scalar, SourceSize);
    EmitFloatInRange(Function, WasmScratchLocal2, SourceSize, DestinationSize, false);

    Function.If();
    if (!DeadResult) {
      EmitConversionFromLocal(Function, WasmScratchLocal2, SourceSize, DestinationSize);
      Function.LocalSet(WasmArithmeticResultLocal);
    }

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    Function.If();
    EmitSetStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();

    Function.Else();
    if (!DeadResult) {
      EmitSignedIndefinite(Function, DestinationSize);
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    EmitSetStickyMXCSRFlag(Function, 1); // Invalid is IE only; do not add PE.
    Function.End();
    EmitCommitFloatToGPR(Context, DeadResult, DestinationLocal);
    Function.End();
  }
} // namespace

void EmitFloatIntegerConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  // x87 integer stores use the current x87 rounding mode and exception state,
  // which is handled by the dedicated soft-float lowering. Keep the SSE
  // conversion path below unchanged for instructions that virtualize MXCSR.
  switch (IROp->Op) {
  case IR::IROps::OP_FLOAT_TOGPR_ZS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Float_ToGPR_ZS>(CodeNode);
    if (!Op->SSEInstruction) {
      EmitX87FloatToInteger(Context, CodeNode, Op->Scalar, Op->SrcElementSize, IROp->Size, true);
      return;
    }
    break;
  }
  case IR::IROps::OP_FLOAT_TOGPR_S: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Float_ToGPR_S>(CodeNode);
    if (!Op->SSEInstruction) {
      EmitX87FloatToInteger(Context, CodeNode, Op->Scalar, Op->SrcElementSize, IROp->Size, false);
      return;
    }
    break;
  }
  default: break;
  }

  Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit, "Wasm64 SSE float-to-integer lowering supports only i32/i64 "
                                                                                "destinations");

  const bool DeadResult = IsDeadFloatIntegerResult(CodeNode, IR::GetName(IROp->Op));
  const uint32_t DestinationLocal = DeadResult ? 0 : FloatIntegerDestinationLocal(CodeNode);

  // Track this instruction's new status separately from the sticky MXCSR bits.
  // Destination writes follow the synchronous exception check.
  Context.Function.I64Const(0);
  Context.Function.LocalSet(WasmForeignGenerationLocal);

  switch (IROp->Op) {
  case IR::IROps::OP_FLOAT_TOGPR_ZS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Float_ToGPR_ZS>(CodeNode);
    Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 Float_ToGPR_ZS supports only "
                                                                                                  "f32/f64 sources");
    auto& Function = Context.Function;
    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitSnapshotRawScalarBits(Context, Op->Scalar, Op->SrcElementSize);
        EmitFloatInRange(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size, true);
        Function.If();
        EmitConversionFromLocal(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size);
        Function.LocalSet(DestinationLocal);
        Function.Else();
        EmitSignedIndefinite(Function, IROp->Size);
        Function.LocalSet(DestinationLocal);
        Function.End();
      }
      return;
    }
    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    // Exceptions are masked under 0x1F80/0x9FC0, so skip #XM delivery while still
    // applying DAZ (for 0x9FC0) and updating sticky MXCSR.PE/IE.
    EmitSnapshotScalarBits(Context, Op->Scalar, Op->SrcElementSize);
    EmitFloatInRange(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size, true);
    Function.If();
    if (!DeadResult) {
      EmitConversionFromLocal(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size);
      Function.LocalSet(DestinationLocal);
    }
    EmitHasFractionalBits(Function, Op->SrcElementSize);
    Function.If();
    EmitOrStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();
    Function.Else();
    if (!DeadResult) {
      EmitSignedIndefinite(Function, IROp->Size);
      Function.LocalSet(DestinationLocal);
    }
    EmitOrStickyMXCSRFlag(Function, 1); // MXCSR.IE; invalid does not add PE.
    Function.End();
    Function.Else();

    EmitSnapshotScalarBits(Context, Op->Scalar, Op->SrcElementSize);
    EmitFloatInRange(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size, true);

    // Both arms are void and assign the same i64 local. The signed Wasm
    // conversion runs only after the truncated input has passed the range test.
    Function.If();
    if (!DeadResult) {
      EmitConversionFromLocal(Function, WasmScratchLocal0, Op->SrcElementSize, IROp->Size);
      Function.LocalSet(WasmArithmeticResultLocal);
    }

    EmitHasFractionalBits(Function, Op->SrcElementSize);
    Function.If();
    EmitSetStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();

    Function.Else();
    if (!DeadResult) {
      EmitSignedIndefinite(Function, IROp->Size);
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    EmitSetStickyMXCSRFlag(Function, 1); // MXCSR.IE; invalid does not add PE.
    Function.End();
    EmitCommitFloatToGPR(Context, DeadResult, DestinationLocal);
    Function.End();
    return;
  }
  case IR::IROps::OP_FLOAT_TOGPR_S: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Float_ToGPR_S>(CodeNode);
    Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 Float_ToGPR_S supports only "
                                                                                                  "f32/f64 sources");
    EmitRoundedFloatToGPR(Context, Op->Scalar, Op->SrcElementSize, IROp->Size, DeadResult, DestinationLocal);
    return;
  }
  default: Require(false, "Wasm64 float-to-integer lowering received unsupported opcode {}", IR::GetName(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
