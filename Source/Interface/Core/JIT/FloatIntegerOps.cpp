// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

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

  void EmitScalarF32BitsValue(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
  }

  void EmitScalarF64BitsValue(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
  }

  // The input is snapshotted before the destination is written, then MXCSR.DAZ
  // converts a subnormal source to signed zero without changing its sign bit.
  void EmitApplyDAZ(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR while applying DAZ");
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

  void EmitSnapshotScalarBits(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize) {
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Scalar);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not snapshot a scalar float-to-integer input");
    if (SourceSize == IR::OpSize::i32Bit) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    }
    Function.LocalSet(WasmScratchLocal0);
    EmitApplyDAZ(Function, SourceSize);
  }

  void EmitF32InRange(CodeEmitter::FunctionEmitter& Function, IR::OpSize DestinationSize) {
    const float Minimum = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(-0x1p31) : static_cast<float>(-0x1p63);
    const float MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(0x1p31) : static_cast<float>(0x1p63);

    // Range-check the value after truncation. This accepts fractional inputs
    // just below the signed minimum when they truncate to that minimum.
    EmitScalarF32BitsValue(Function);
    Function.F32Trunc();
    Function.F32Const(Minimum);
    Function.F32Ge();
    EmitScalarF32BitsValue(Function);
    Function.F32Trunc();
    Function.F32Const(MaximumExclusive);
    Function.F32Lt();
    Function.I32And();
  }

  void EmitF64InRange(CodeEmitter::FunctionEmitter& Function, IR::OpSize DestinationSize) {
    const double Minimum = DestinationSize == IR::OpSize::i32Bit ? -0x1p31 : -0x1p63;
    const double MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? 0x1p31 : 0x1p63;

    // Wasm floating comparisons are false for NaN, so unordered inputs select
    // the signed-indefinite result without entering a trapping conversion.
    EmitScalarF64BitsValue(Function);
    Function.F64Trunc();
    Function.F64Const(Minimum);
    Function.F64Ge();
    EmitScalarF64BitsValue(Function);
    Function.F64Trunc();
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

  void EmitValidConversion(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize, IR::OpSize DestinationSize) {
    Function.LocalGet(WasmScratchLocal0);
    if (SourceSize == IR::OpSize::i32Bit) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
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

  void EmitSetStickyMXCSRFlag(CodeEmitter::FunctionEmitter& Function, uint32_t Flag) {
    Function.I64Const(Flag);
    Function.LocalSet(WasmForeignGenerationLocal);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR while setting float-to-integer exception");
    Function.I64Const(Flag);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not set MXCSR float-to-integer exception");
  }

  void EmitF32HasFractionalBits(CodeEmitter::FunctionEmitter& Function) {
    EmitScalarF32BitsValue(Function);
    EmitScalarF32BitsValue(Function);
    Function.F32Trunc();
    Function.F32Eq();
    Function.I32Eqz();
  }

  void EmitF64HasFractionalBits(CodeEmitter::FunctionEmitter& Function) {
    EmitScalarF64BitsValue(Function);
    EmitScalarF64BitsValue(Function);
    Function.F64Trunc();
    Function.F64Eq();
    Function.I32Eqz();
  }

  void EmitLoadMXCSRMode(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR rounding mode for float-to-integer conversion");
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitF32RoundToBits(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Mode) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    switch (Mode) {
    case IR::RoundMode::Nearest: Function.F32Nearest(); break;
    case IR::RoundMode::NegInfinity: Function.F32Floor(); break;
    case IR::RoundMode::PosInfinity: Function.F32Ceil(); break;
    case IR::RoundMode::TowardsZero: Function.F32Trunc(); break;
    default: Require(false, "Wasm64 scalar f32 CVT has invalid static round mode {}", static_cast<uint32_t>(Mode)); break;
    }
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal2);
  }

  void EmitF64RoundToBits(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Mode) {
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
    switch (Mode) {
    case IR::RoundMode::Nearest: Function.F64Nearest(); break;
    case IR::RoundMode::NegInfinity: Function.F64Floor(); break;
    case IR::RoundMode::PosInfinity: Function.F64Ceil(); break;
    case IR::RoundMode::TowardsZero: Function.F64Trunc(); break;
    default: Require(false, "Wasm64 scalar f64 CVT has invalid static round mode {}", static_cast<uint32_t>(Mode)); break;
    }
    Function.I64ReinterpretF64();
    Function.LocalSet(WasmScratchLocal2);
  }

  void EmitHostRoundedScalar(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize) {
    auto& Function = Context.Function;
    EmitSnapshotScalarBits(Context, Scalar, SourceSize);
    EmitLoadMXCSRMode(Function);

    if (SourceSize == IR::OpSize::i32Bit) {
      EmitF32RoundToBits(Function, IR::RoundMode::Nearest);
    } else {
      EmitF64RoundToBits(Function, IR::RoundMode::Nearest);
    }

    for (uint32_t Mode = 1; Mode < 4; ++Mode) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(Mode);
      Function.I64Eq();
      Function.If();
      if (SourceSize == IR::OpSize::i32Bit) {
        EmitF32RoundToBits(Function, static_cast<IR::RoundMode>(Mode));
      } else {
        EmitF64RoundToBits(Function, static_cast<IR::RoundMode>(Mode));
      }
      Function.End();
    }
  }

  void EmitRoundedF32InRange(CodeEmitter::FunctionEmitter& Function, IR::OpSize DestinationSize) {
    const float Minimum = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(-0x1p31) : static_cast<float>(-0x1p63);
    const float MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? static_cast<float>(0x1p31) : static_cast<float>(0x1p63);

    Function.LocalGet(WasmScratchLocal2);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Const(Minimum);
    Function.F32Ge();
    Function.LocalGet(WasmScratchLocal2);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Const(MaximumExclusive);
    Function.F32Lt();
    Function.I32And();
  }

  void EmitRoundedF64InRange(CodeEmitter::FunctionEmitter& Function, IR::OpSize DestinationSize) {
    const double Minimum = DestinationSize == IR::OpSize::i32Bit ? -0x1p31 : -0x1p63;
    const double MaximumExclusive = DestinationSize == IR::OpSize::i32Bit ? 0x1p31 : 0x1p63;

    Function.LocalGet(WasmScratchLocal2);
    Function.F64ReinterpretI64();
    Function.F64Const(Minimum);
    Function.F64Ge();
    Function.LocalGet(WasmScratchLocal2);
    Function.F64ReinterpretI64();
    Function.F64Const(MaximumExclusive);
    Function.F64Lt();
    Function.I32And();
  }

  void EmitValidRoundedConversion(CodeEmitter::FunctionEmitter& Function, IR::OpSize SourceSize, IR::OpSize DestinationSize) {
    Function.LocalGet(WasmScratchLocal2);
    if (SourceSize == IR::OpSize::i32Bit) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
    EmitTruncatingFloatToSignedInteger(Function, SourceSize, DestinationSize);
  }

  void EmitRoundedFloatToGPR(LoweringContext& Context, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize, IR::OpSize DestinationSize,
                             uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    EmitHostRoundedScalar(Context, Scalar, SourceSize);
    if (SourceSize == IR::OpSize::i32Bit) {
      EmitRoundedF32InRange(Function, DestinationSize);
    } else {
      EmitRoundedF64InRange(Function, DestinationSize);
    }

    Function.If();
    EmitValidRoundedConversion(Function, SourceSize, DestinationSize);
    Function.LocalSet(WasmArithmeticResultLocal);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    Function.If();
    EmitSetStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();

    Function.Else();
    EmitSignedIndefinite(Function, DestinationSize);
    Function.LocalSet(WasmArithmeticResultLocal);
    EmitSetStickyMXCSRFlag(Function, 1); // Invalid is IE only; do not add PE.
    Function.End();
    EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitFloatIntegerConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t DestinationLocal = FloatIntegerDestinationLocal(CodeNode);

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
    EmitSnapshotScalarBits(Context, Op->Scalar, Op->SrcElementSize);

    if (Op->SrcElementSize == IR::OpSize::i32Bit) {
      EmitF32InRange(Function, IROp->Size);
    } else {
      EmitF64InRange(Function, IROp->Size);
    }

    // Both arms are void and assign the same i64 local. The signed Wasm
    // conversion runs only after the truncated input has passed the range test.
    Function.If();
    EmitValidConversion(Function, Op->SrcElementSize, IROp->Size);
    Function.LocalSet(WasmArithmeticResultLocal);

    if (Op->SrcElementSize == IR::OpSize::i32Bit) {
      EmitF32HasFractionalBits(Function);
    } else {
      EmitF64HasFractionalBits(Function);
    }
    Function.If();
    EmitSetStickyMXCSRFlag(Function, 1 << 5); // MXCSR.PE
    Function.End();

    Function.Else();
    EmitSignedIndefinite(Function, IROp->Size);
    Function.LocalSet(WasmArithmeticResultLocal);
    EmitSetStickyMXCSRFlag(Function, 1); // MXCSR.IE; invalid does not add PE.
    Function.End();
    EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(DestinationLocal);
    return;
  }
  case IR::IROps::OP_FLOAT_TOGPR_S: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Float_ToGPR_S>(CodeNode);
    Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 Float_ToGPR_S supports only "
                                                                                                  "f32/f64 sources");
    EmitRoundedFloatToGPR(Context, Op->Scalar, Op->SrcElementSize, IROp->Size, DestinationLocal);
    return;
  }
  default: Require(false, "Wasm64 float-to-integer lowering received unsupported opcode {}", IR::GetName(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
