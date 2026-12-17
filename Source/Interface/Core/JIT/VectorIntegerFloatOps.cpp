// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "IntegerFloatConversion.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  uint32_t VectorIntegerFloatDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 vector integer-to-float has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector "
                                                                                                                 "integer-to-float result "
                                                                                                                 "must use an allocated or "
                                                                                                                 "fixed FPR local");
    return LocalForRegister(Destination);
  }

  uint32_t VectorIntegerFloatSourceBits(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
    Require(!Value.IsInvalid(), "Wasm64 Vector_SToF received an invalid FPR source");
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 Vector_SToF source is "
                                                                                                           "not assigned to an FPR local");
    if (Register.AsRegClass() == IR::RegClass::FPR) {
      Require(Register.Reg < WasmFPRLocalCount, "Wasm64 Vector_SToF source FPR {} is out of range", Register.Reg);
    } else {
      Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 Vector_SToF source fixed FPR {} is out of range", Register.Reg);
    }

    return Value.IsImmediate() ? 128 : IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
  }

  void EmitLoadMXCSRMode(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for vector integer-to-float conversion");
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitSignedI32Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane, uint32_t SourceLocal) {
    Function.LocalGet(SourceLocal);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract signed i32 lane {} for conversion", Lane);
    Function.I64ExtendI32U();
    Function.I64Const(32);
    Function.I64Shl();
    Function.I64Const(32);
    Function.I64ShrS();
    Function.LocalSet(WasmScratchLocal0);
  }

  void EmitSignedI64Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane, uint32_t SourceLocal) {
    Function.LocalGet(SourceLocal);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 could not extract signed i64 lane {} for conversion", Lane);
    Function.LocalSet(WasmScratchLocal0);
  }

  void EmitAccumulatePrecisionFlag(CodeEmitter::FunctionEmitter& Function) {
    Function.I64ExtendI32U();
    Function.I64Const(5);
    Function.I64Shl();
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Or();
    Function.LocalSet(WasmForeignGenerationLocal);
  }

  void EmitAccumulateI32ToF32Precision(CodeEmitter::FunctionEmitter& Function) {
    // i32 converts exactly to f64, so compare the widened f32 result with the
    // exact source value to identify PE raised by this lane.
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ConvertI64S();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
    Function.F64Ne();
    EmitAccumulatePrecisionFlag(Function);
  }

  void EmitAccumulateI64ToF64Precision(CodeEmitter::FunctionEmitter& Function) {
    // The conversion helper leaves |input| in ScratchLocal2. Compare that
    // exact unsigned magnitude with the rounded floating result's magnitude;
    // this also handles INT64_MIN without signed abs overflow.
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(0x7fff'ffff'ffff'ffffLL);
    Function.I64And();
    Function.F64ReinterpretI64();
    Function.I64TruncF64U();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    EmitAccumulatePrecisionFlag(Function);
  }

  void EmitVectorSignedIntegerToFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 Vector_SToF supports only 64/128-bit vectors (got {} bits)", static_cast<uint8_t>(IROp->Size) * 8);
    Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 Vector_SToF supports only signed i32/i64-to-f32/f64 lanes (got {} bits)", static_cast<uint8_t>(IROp->ElementSize) * 8);

    const auto* Op = Context.IR.GetOp<IR::IROp_Vector_SToF>(CodeNode);
    auto& Function = Context.Function;
    const uint32_t DestinationLocal = VectorIntegerFloatDestinationLocal(CodeNode);
    const uint32_t ResultBytes = static_cast<uint8_t>(IROp->Size);
    const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(ResultBytes % ElementBytes == 0, "Wasm64 Vector_SToF result width is not a whole number of elements");
    const uint32_t LaneCount = ResultBytes / ElementBytes;

    const uint32_t SourceBits = VectorIntegerFloatSourceBits(Context.IR, Op->Vector);
    Require(SourceBits == 64 || SourceBits == 128, "Wasm64 Vector_SToF source has unsupported width {}", SourceBits);
    Require(SourceBits >= ResultBytes * 8, "Wasm64 Vector_SToF source is narrower than its result width");

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (IROp->ElementSize == IR::OpSize::i32Bit) {
        EmitFPRValue(Function, Context.IR, Op->Vector);
        Function.F32x4ConvertI32x4S();
        if (IROp->Size == IR::OpSize::i64Bit) {
          Function.I64Const(0);
          Require(Function.I64x2ReplaceLane(1), "Wasm64 could not zero high lane for 64-bit Vector_SToF");
        }
        Function.LocalSet(DestinationLocal);
        return;
      }

      EmitFPRValue(Function, Context.IR, Op->Vector);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract i64 lane 0 for NativeFloatMath Vector_SToF");
      Function.F64ConvertI64S();
      Require(Function.F64x2ReplaceLane(0), "Wasm64 could not replace f64 lane 0 for NativeFloatMath Vector_SToF");
      if (IROp->Size == IR::OpSize::i128Bit) {
        Function.LocalGet(WasmSystemVectorLocal);
        Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract i64 lane 1 for NativeFloatMath Vector_SToF");
        Function.F64ConvertI64S();
        Require(Function.F64x2ReplaceLane(1), "Wasm64 could not replace f64 lane 1 for NativeFloatMath Vector_SToF");
      }
      Function.LocalSet(DestinationLocal);
      return;
    }

    // Keep the complete source stable before clearing/writing the output. The
    // result register may alias this source register.
    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitLoadMXCSRMode(Function);

    // The 64-bit form is used by 3DNow conversions. Keep its existing path and
    // exception behavior separate from the 128-bit SSE conversion path.
    if (IROp->Size == IR::OpSize::i64Bit) {
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalSet(DestinationLocal);

      if (IROp->ElementSize == IR::OpSize::i32Bit) {
        for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
          EmitSignedI32Lane(Function, Lane, WasmSystemVectorLocal);
          EmitSignedI32ToF32Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);

          Function.LocalGet(DestinationLocal);
          Function.LocalGet(WasmArithmeticResultLocal);
          Function.I32WrapI64();
          Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not insert converted f32 lane {}", Lane);
          Function.LocalSet(DestinationLocal);
        }
        return;
      }

      for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
        EmitSignedI64Lane(Function, Lane, WasmSystemVectorLocal);
        EmitSignedI64ToF64Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);

        Function.LocalGet(DestinationLocal);
        Function.LocalGet(WasmArithmeticResultLocal);
        Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not insert converted f64 lane {}", Lane);
        Function.LocalSet(DestinationLocal);
      }
      return;
    }

    // SSE destinations are staged separately so an unmasked PE leaves the
    // guest destination untouched. This op only reaches the 128-bit path for
    // SSE producers; the 64-bit 3DNow path returned above.
    Function.V128Const(std::array<uint8_t, 16> {});
    Function.LocalSet(WasmSecondaryVectorLocal);
    Function.I64Const(0);
    Function.LocalSet(WasmForeignGenerationLocal);

    if (IROp->ElementSize == IR::OpSize::i32Bit) {
      if (Context.HasHoistedDefaultMxcsr) {
        Function.LocalGet(WasmDefaultMxcsrLocal);
        Function.I32WrapI64();
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for fast-path");
        Function.I64Const(0xFFC0);
        Function.I64And();
        Function.I64Const(0x1F80);
        Function.I64Eq();
      }
      Function.IfLikely();
      Function.LocalGet(WasmSystemVectorLocal);
      Function.F32x4ConvertI32x4S();
      Function.LocalSet(DestinationLocal);
      Function.Else();
      for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
        EmitSignedI32Lane(Function, Lane, WasmSystemVectorLocal);
        EmitSignedI32ToF32Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
        EmitAccumulateI32ToF32Precision(Function);

        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not stage converted f32 lane {}", Lane);
        Function.LocalSet(WasmSecondaryVectorLocal);
      }

      EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalSet(DestinationLocal);
      Function.End();
      return;
    }

    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitSignedI64Lane(Function, Lane, WasmSystemVectorLocal);
      EmitSignedI64ToF64Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
      EmitAccumulateI64ToF64Precision(Function);

      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmArithmeticResultLocal);
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not stage converted f64 lane {}", Lane);
      Function.LocalSet(WasmSecondaryVectorLocal);
    }

    EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitVectorIntegerFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VECTOR_STOF: EmitVectorSignedIntegerToFloat(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
