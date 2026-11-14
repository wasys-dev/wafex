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

  void EmitExactF64(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal) {
    Function.LocalGet(InputLocal);
    Function.F64ConvertI64S();
  }

  void EmitRoundedF32AsF64(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal) {
    Function.LocalGet(OutputLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
  }

  void EmitRoundedGreaterThanExact(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    EmitExactF64(Function, InputLocal);
    EmitRoundedF32AsF64(Function, OutputLocal);
    Function.F64Lt(); // exact < rounded
  }

  void EmitRoundedLessThanExact(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    EmitExactF64(Function, InputLocal);
    EmitRoundedF32AsF64(Function, OutputLocal);
    Function.F64Gt(); // exact > rounded
  }

  void EmitF32BitStep(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal, int32_t Step) {
    Function.LocalGet(OutputLocal);
    Function.I32WrapI64();
    Function.I32Const(Step);
    Function.I32Add();
    Function.I64ExtendI32U();
    Function.LocalSet(OutputLocal);
  }

  void EmitNextF32Up(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF32BitStep(Function, OutputLocal, -1);
    Function.Else();
    EmitF32BitStep(Function, OutputLocal, 1);
    Function.End();
  }

  void EmitNextF32Down(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF32BitStep(Function, OutputLocal, 1);
    Function.Else();
    EmitF32BitStep(Function, OutputLocal, -1);
    Function.End();
  }

  void EmitI32DirectedRoundingCorrection(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal) {
    // RC=down: if nearest rounded above exact, step down once.
    Function.LocalGet(ModeLocal);
    Function.I64Const(1);
    Function.I64Eq();
    Function.If();
    EmitRoundedGreaterThanExact(Function, InputLocal, OutputLocal);
    Function.If();
    EmitNextF32Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();

    // RC=up: if nearest rounded below exact, step up once.
    Function.LocalGet(ModeLocal);
    Function.I64Const(2);
    Function.I64Eq();
    Function.If();
    EmitRoundedLessThanExact(Function, InputLocal, OutputLocal);
    Function.If();
    EmitNextF32Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();

    // RC=toward zero: adjust only if nearest rounded away from zero.
    Function.LocalGet(ModeLocal);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitRoundedLessThanExact(Function, InputLocal, OutputLocal);
    Function.If();
    EmitNextF32Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitRoundedGreaterThanExact(Function, InputLocal, OutputLocal);
    Function.If();
    EmitNextF32Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitRoundedF64Magnitude(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal) {
    Function.LocalGet(OutputLocal);
    Function.I64Const(0x7FFF'FFFF'FFFF'FFFFLL);
    Function.I64And();
    Function.F64ReinterpretI64();
    Function.I64TruncF64U();
  }

  void EmitRoundedF32Magnitude(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal) {
    Function.LocalGet(OutputLocal);
    Function.I32WrapI64();
    Function.I32Const(0x7FFF'FFFF);
    Function.I32And();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
    Function.I64TruncF64U();
  }

  void EmitF64MagnitudeGreaterThanInput(CodeEmitter::FunctionEmitter& Function, uint32_t MagnitudeLocal, uint32_t OutputLocal) {
    EmitRoundedF64Magnitude(Function, OutputLocal);
    Function.LocalGet(MagnitudeLocal);
    Function.I64GtU();
  }

  void EmitF64MagnitudeLessThanInput(CodeEmitter::FunctionEmitter& Function, uint32_t MagnitudeLocal, uint32_t OutputLocal) {
    EmitRoundedF64Magnitude(Function, OutputLocal);
    Function.LocalGet(MagnitudeLocal);
    Function.I64LtU();
  }

  void EmitF32MagnitudeGreaterThanInput(CodeEmitter::FunctionEmitter& Function, uint32_t MagnitudeLocal, uint32_t OutputLocal) {
    EmitRoundedF32Magnitude(Function, OutputLocal);
    Function.LocalGet(MagnitudeLocal);
    Function.I64GtU();
  }

  void EmitF32MagnitudeLessThanInput(CodeEmitter::FunctionEmitter& Function, uint32_t MagnitudeLocal, uint32_t OutputLocal) {
    EmitRoundedF32Magnitude(Function, OutputLocal);
    Function.LocalGet(MagnitudeLocal);
    Function.I64LtU();
  }

  void EmitF64BitStep(CodeEmitter::FunctionEmitter& Function, uint32_t OutputLocal, int64_t Step) {
    Function.LocalGet(OutputLocal);
    Function.I64Const(Step);
    Function.I64Add();
    Function.LocalSet(OutputLocal);
  }

  void EmitNextF64Up(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF64BitStep(Function, OutputLocal, -1);
    Function.Else();
    EmitF64BitStep(Function, OutputLocal, 1);
    Function.End();
  }

  void EmitNextF64Down(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t OutputLocal) {
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF64BitStep(Function, OutputLocal, 1);
    Function.Else();
    EmitF64BitStep(Function, OutputLocal, -1);
    Function.End();
  }

  void EmitI64DirectedRoundingCorrection(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal,
                                         uint32_t OutputLocal, uint32_t MagnitudeLocal) {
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
    EmitF64MagnitudeLessThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF64MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();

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
    EmitF64MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF64MagnitudeLessThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();

    // RC=toward zero: correct only when |rounded| exceeds the exact magnitude.
    Function.LocalGet(ModeLocal);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF64MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF64MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF64Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitI64ToF32DirectedRoundingCorrection(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal,
                                              uint32_t OutputLocal, uint32_t MagnitudeLocal) {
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
    EmitF32MagnitudeLessThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF32MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();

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
    EmitF32MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF32MagnitudeLessThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
    Function.End();

    // RC=toward zero: correct only when |rounded| exceeds the exact magnitude.
    Function.LocalGet(ModeLocal);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    Function.LocalGet(InputLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.If();
    EmitF32MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Up(Function, InputLocal, OutputLocal);
    Function.End();
    Function.Else();
    EmitF32MagnitudeGreaterThanInput(Function, MagnitudeLocal, OutputLocal);
    Function.If();
    EmitNextF32Down(Function, InputLocal, OutputLocal);
    Function.End();
    Function.End();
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

  EmitExactF64(Function, InputLocal);
  EmitRoundedF32AsF64(Function, OutputLocal);
  Function.F64Eq();
  Function.I32Eqz();
  Function.If();
  EmitSetStickyPrecisionException(Function);
  EmitI32DirectedRoundingCorrection(Function, InputLocal, ModeLocal, OutputLocal);
  Function.End();
}

void EmitSignedI64ToF32Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal) {
  Require(InputLocal != OutputLocal && ModeLocal != OutputLocal, "Wasm64 signed i64-to-f32 helper requires distinct input/mode/output "
                                                                 "locals");
  Require(InputLocal != WasmScratchLocal2 && ModeLocal != WasmScratchLocal2 && OutputLocal != WasmScratchLocal2, "Wasm64 signed i64-to-f32 "
                                                                                                                 "helper reserves "
                                                                                                                 "ScratchLocal2 for the "
                                                                                                                 "unsigned magnitude");

  Function.LocalGet(InputLocal);
  Function.F32ConvertI64S();
  Function.I32ReinterpretF32();
  Function.I64ExtendI32U();
  Function.LocalSet(OutputLocal);

  // Compute |input| as unsigned i64, including abs(INT64_MIN) == 2^63.
  Function.LocalGet(InputLocal);
  Function.I64Const(0);
  Function.I64LtS();
  Function.If();
  Function.I64Const(0);
  Function.LocalGet(InputLocal);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();
  Function.LocalGet(InputLocal);
  Function.LocalSet(WasmScratchLocal2);
  Function.End();

  EmitRoundedF32Magnitude(Function, OutputLocal);
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Ne();
  Function.If();
  EmitSetStickyPrecisionException(Function);
  EmitI64ToF32DirectedRoundingCorrection(Function, InputLocal, ModeLocal, OutputLocal, WasmScratchLocal2);
  Function.End();
}

void EmitSignedI64ToF64Bits(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ModeLocal, uint32_t OutputLocal, bool UpdateMXCSR) {
  Require(InputLocal != OutputLocal && ModeLocal != OutputLocal, "Wasm64 signed i64-to-f64 helper requires distinct input/mode/output "
                                                                 "locals");
  Require(InputLocal != WasmScratchLocal2 && ModeLocal != WasmScratchLocal2 && OutputLocal != WasmScratchLocal2, "Wasm64 signed i64-to-f64 "
                                                                                                                 "helper reserves "
                                                                                                                 "ScratchLocal2 for the "
                                                                                                                 "unsigned magnitude");

  Function.LocalGet(InputLocal);
  Function.F64ConvertI64S();
  Function.I64ReinterpretF64();
  Function.LocalSet(OutputLocal);

  // Compute |input| as unsigned i64, including abs(INT64_MIN) == 2^63.
  Function.LocalGet(InputLocal);
  Function.I64Const(0);
  Function.I64LtS();
  Function.If();
  Function.I64Const(0);
  Function.LocalGet(InputLocal);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();
  Function.LocalGet(InputLocal);
  Function.LocalSet(WasmScratchLocal2);
  Function.End();

  EmitRoundedF64Magnitude(Function, OutputLocal);
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Ne();
  Function.If();
  if (UpdateMXCSR) {
    EmitSetStickyPrecisionException(Function);
  }
  EmitI64DirectedRoundingCorrection(Function, InputLocal, ModeLocal, OutputLocal, WasmScratchLocal2);
  Function.End();
}

void EmitIntegerToFloatPrecisionFlag(CodeEmitter::FunctionEmitter& Function, uint32_t InputLocal, uint32_t ResultLocal,
                                     uint32_t DestinationElementBytes, uint32_t OutputLocal) {
  constexpr uint64_t F32MagnitudeMask = 0x7fff'ffffULL;
  constexpr uint64_t F64MagnitudeMask = 0x7fff'ffff'ffff'ffffULL;
  Require(DestinationElementBytes == sizeof(float) || DestinationElementBytes == sizeof(double), "Wasm64 integer-to-float precision status "
                                                                                                 "supports only f32/f64 destinations");
  Require(InputLocal != ResultLocal && InputLocal != OutputLocal && ResultLocal != OutputLocal, "Wasm64 integer-to-float precision status "
                                                                                                "requires distinct locals");

  // Convert the rounded result's magnitude back to an unsigned integer. It
  // equals |input| exactly iff the integer-to-float operation was exact.
  Function.LocalGet(ResultLocal);
  if (DestinationElementBytes == sizeof(float)) {
    Function.I32WrapI64();
    Function.I32Const(static_cast<int32_t>(F32MagnitudeMask));
    Function.I32And();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
  } else {
    Function.I64Const(static_cast<int64_t>(F64MagnitudeMask));
    Function.I64And();
    Function.F64ReinterpretI64();
  }
  Function.I64TruncF64U();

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
  Function.I64Ne();
  Function.I64ExtendI32U();
  Function.I64Const(5);
  Function.I64Shl();
  Function.LocalSet(OutputLocal);
}
} // namespace FEXCore::CPU::Wasm64
