// SPDX-License-Identifier: MIT
#include "IntegerFloatConversion.h"

#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  void EmitSetStickyPrecisionException(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR while setting precision exception");
    Function.I64Const(1 << 5);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not set MXCSR precision exception");
  }

  void EmitRoundedF32AsF64(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal) {
    Function.LocalGet(OutputLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
  }

  void EmitRoundedCompareExact(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal, bool GreaterThan) {
    Function.LocalGet(InputLocal);
    Function.F64ConvertI64S();
    EmitRoundedF32AsF64(Function, OutputLocal);
    if (GreaterThan) {
      Function.F64Lt(); // exact < rounded
    } else {
      Function.F64Gt(); // exact > rounded
    }
  }

  void EmitFloatBitStep(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal, bool IsF64, int64_t Step) {
    Function.LocalGet(OutputLocal);
    if (IsF64) {
      Function.I64Const(Step);
      Function.I64Add();
    } else {
      Function.I32WrapI64();
      Function.I32Const(static_cast<int32_t>(Step));
      Function.I32Add();
      Function.I64ExtendI32U();
    }
    Function.LocalSet(OutputLocal);
  }

  void EmitStepFloat(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal, bool IsF64, bool StepUp) {
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitFloatBitStep(Function, OutputLocal, IsF64, StepUp ? -1 : 1);
    Function.Else();
    EmitFloatBitStep(Function, OutputLocal, IsF64, StepUp ? 1 : -1);
    Function.End();
  }

  void EmitI32DirectedRoundingCorrection(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal) {
    // RC=down: if nearest rounded above exact, step down once.
    Function.LocalGet(ModeLocal);
    Function.I64Const(1);
    Function.I64Eq();
    Function.If();
    EmitRoundedCompareExact(Function, InputLocal, OutputLocal, true);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, false, false);
    Function.End();
    Function.Else();

    // RC=up: if nearest rounded below exact, step up once.
    Function.LocalGet(ModeLocal);
    Function.I64Const(2);
    Function.I64Eq();
    Function.If();
    EmitRoundedCompareExact(Function, InputLocal, OutputLocal, false);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, false, true);
    Function.End();
    Function.Else();

    // RC=toward zero: adjust only if nearest rounded away from zero.
    Function.LocalGet(ModeLocal);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitRoundedCompareExact(Function, InputLocal, OutputLocal, false);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, false, true);
    Function.End();
    Function.Else();
    EmitRoundedCompareExact(Function, InputLocal, OutputLocal, true);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, false, false);
    Function.End();
    Function.End();
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitRoundedFloatMagnitude(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal, bool IsF64) {
    Function.LocalGet(OutputLocal);
    if (IsF64) {
      Function.I64Const(0x7FFF'FFFF'FFFF'FFFFLL);
      Function.I64And();
      Function.F64ReinterpretI64();
    } else {
      Function.I32WrapI64();
      Function.I32Const(0x7FFF'FFFF);
      Function.I32And();
      Function.F32ReinterpretI32();
      Function.F64PromoteF32();
    }
    Function.I64TruncF64U();
  }

  void EmitFloatMagnitudeCmpInput(CodeEmitter::FunctionEmitter& Function, uint32_t MagnitudeLocal, uint32_t OutputLocal, bool IsF64,
                                  bool GreaterThan) {
    EmitRoundedFloatMagnitude(Function, OutputLocal, IsF64);
    Function.LocalGet(MagnitudeLocal);
    if (GreaterThan) {
      Function.I64GtU();
    } else {
      Function.I64LtU();
    }
  }

  void EmitI64ToFloatDirectedRoundingCorrection(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal,
                                                uint32_t OutputLocal, uint32_t MagnitudeLocal, bool IsF64) {
    // RC=down: for negative values, r<m means the rounded value is too high;
    // for positive values, r>m means it is too high.
    Function.LocalGet(ModeLocal);
    Function.I64Const(1);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitFloatMagnitudeCmpInput(Function, MagnitudeLocal, OutputLocal, IsF64, false);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, false);
    Function.End();
    Function.Else();
    EmitFloatMagnitudeCmpInput(Function, MagnitudeLocal, OutputLocal, IsF64, true);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, false);
    Function.End();
    Function.End();
    Function.Else();

    // RC=up: for negative values, r>m means rounded below exact; for positive,
    // r<m means rounded below exact.
    Function.LocalGet(ModeLocal);
    Function.I64Const(2);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitFloatMagnitudeCmpInput(Function, MagnitudeLocal, OutputLocal, IsF64, true);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, true);
    Function.End();
    Function.Else();
    EmitFloatMagnitudeCmpInput(Function, MagnitudeLocal, OutputLocal, IsF64, false);
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, true);
    Function.End();
    Function.End();
    Function.Else();

    // RC=toward zero: correct only when |rounded| exceeds the exact magnitude.
    Function.LocalGet(ModeLocal);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    EmitFloatMagnitudeCmpInput(Function, MagnitudeLocal, OutputLocal, IsF64, true);
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, true);
    Function.Else();
    EmitStepFloat(Function, InputLocal, OutputLocal, IsF64, false);
    Function.End();
    Function.End();
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitUnsignedAbsI64(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal) {
    // (x ^ sign(x)) - sign(x) computes |x| modulo 2^64, including INT64_MIN.
    Function.LocalGet(InputLocal);
    Function.LocalGet(InputLocal);
    Function.I64Const(63);
    Function.I64ShrS();
    Function.I64Xor();
    Function.LocalGet(InputLocal);
    Function.I64Const(63);
    Function.I64ShrS();
    Function.I64Sub();
  }

  void EmitSignedI64ToFloatBits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal,
                                bool IsF64, bool UpdateMXCSR) {
    Require(InputLocal != OutputLocal && ModeLocal != OutputLocal, "Wasm64 signed i64-to-float helper requires distinct input/mode/output "
                                                                   "locals");
    Require(InputLocal != WasmScratchLocal2 && ModeLocal != WasmScratchLocal2 && OutputLocal != WasmScratchLocal2, "Wasm64 signed i64-to-float "
                                                                                                                    "helper reserves "
                                                                                                                    "ScratchLocal2 for the "
                                                                                                                    "unsigned magnitude");

    Function.LocalGet(InputLocal);
    if (IsF64) {
      Function.F64ConvertI64S();
      Function.I64ReinterpretF64();
    } else {
      Function.F32ConvertI64S();
      Function.I32ReinterpretF32();
      Function.I64ExtendI32U();
    }
    Function.LocalSet(OutputLocal);

    EmitUnsignedAbsI64(Function, InputLocal);
    Function.LocalSet(WasmScratchLocal2);

    EmitRoundedFloatMagnitude(Function, OutputLocal, IsF64);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    Function.If();
    if (UpdateMXCSR) {
      EmitSetStickyPrecisionException(Function);
    }
    EmitI64ToFloatDirectedRoundingCorrection(Function, InputLocal, ModeLocal, OutputLocal, WasmScratchLocal2, IsF64);
    Function.End();
  }
} // namespace

void EmitSignedI32ToF32Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal) {
  Require(InputLocal != OutputLocal && ModeLocal != OutputLocal, "Wasm64 signed i32-to-f32 helper requires distinct input/mode/output "
                                                                 "locals");

  Function.LocalGet(InputLocal);
  Function.I32WrapI64();
  Function.F32ConvertI32S();
  Function.I32ReinterpretF32();
  Function.I64ExtendI32U();
  Function.LocalSet(OutputLocal);

  Function.LocalGet(InputLocal);
  Function.F64ConvertI64S();
  EmitRoundedF32AsF64(Function, OutputLocal);
  Function.F64Ne();
  Function.If();
  EmitSetStickyPrecisionException(Function);
  EmitI32DirectedRoundingCorrection(Function, InputLocal, ModeLocal, OutputLocal);
  Function.End();
}

void EmitSignedI64ToF32Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal) {
  EmitSignedI64ToFloatBits(Function, InputLocal, ModeLocal, OutputLocal, false, true);
}

void EmitSignedI64ToF64Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal, bool UpdateMXCSR) {
  EmitSignedI64ToFloatBits(Function, InputLocal, ModeLocal, OutputLocal, true, UpdateMXCSR);
}

void EmitIntegerToFloatPrecisionFlag(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ResultLocal,
                                     uint32_t DestinationElementBytes, uint32_t OutputLocal) {
  Require(DestinationElementBytes == sizeof(float) || DestinationElementBytes == sizeof(double), "Wasm64 integer-to-float precision status "
                                                                                                 "supports only f32/f64 destinations");
  Require(InputLocal != ResultLocal && InputLocal != OutputLocal && ResultLocal != OutputLocal, "Wasm64 integer-to-float precision status "
                                                                                                "requires distinct locals");

  // Convert the rounded result's magnitude back to an unsigned integer. It
  // equals |input| exactly iff the integer-to-float operation was exact.
  EmitRoundedFloatMagnitude(Function, ResultLocal, DestinationElementBytes == sizeof(double));
  EmitUnsignedAbsI64(Function, InputLocal);
  Function.I64Ne();
  Function.I64ExtendI32U();
  Function.I64Const(5);
  Function.I64Shl();
  Function.LocalSet(OutputLocal);
}
} // namespace FEXCore::CPU::Wasm64
