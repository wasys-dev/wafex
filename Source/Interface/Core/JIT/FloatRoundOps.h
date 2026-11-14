// SPDX-License-Identifier: MIT
#pragma once

#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64::FloatRoundOps {
inline constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
inline constexpr uint64_t InvalidFlag = UINT64_C(1) << 0;
inline constexpr uint64_t PrecisionFlag = UINT64_C(1) << 5;
inline constexpr uint64_t DAZControl = UINT64_C(1) << 2;

inline void EmitF32Round(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
  switch (Round) {
  case IR::RoundMode::Nearest: Function.F32Nearest(); return;
  case IR::RoundMode::NegInfinity: Function.F32Floor(); return;
  case IR::RoundMode::PosInfinity: Function.F32Ceil(); return;
  case IR::RoundMode::TowardsZero: Function.F32Trunc(); return;
  case IR::RoundMode::Host: break;
  }
  Require(false, "Wasm64 scalar f32 round must use a statically selected mode");
}

inline void EmitF64Round(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
  switch (Round) {
  case IR::RoundMode::Nearest: Function.F64Nearest(); return;
  case IR::RoundMode::NegInfinity: Function.F64Floor(); return;
  case IR::RoundMode::PosInfinity: Function.F64Ceil(); return;
  case IR::RoundMode::TowardsZero: Function.F64Trunc(); return;
  case IR::RoundMode::Host: break;
  }
  Require(false, "Wasm64 scalar f64 round must use a statically selected mode");
}

inline void EmitRoundBits(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, IR::RoundMode Round) {
  Function.LocalGet(WasmScratchLocal0);
  if (ElementSize == IR::OpSize::i32Bit) {
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    EmitF32Round(Function, Round);
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
  } else {
    Function.F64ReinterpretI64();
    EmitF64Round(Function, Round);
    Function.I64ReinterpretF64();
  }
  Function.LocalSet(WasmScratchLocal2);
}

// Packs guest MXCSR.RC in bits 0..1 and DAZ in bit 2 of ScratchLocal1.
inline void EmitLoadControls(CodeEmitter::FunctionEmitter& Function) {
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR rounding control for ROUND");
  Function.I64Const(13);
  Function.I64ShrU();
  Function.I64Const(3);
  Function.I64And();

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR DAZ control for ROUND");
  Function.I64Const(4);
  Function.I64ShrU();
  Function.I64Const(DAZControl);
  Function.I64And();
  Function.I64Or();
  Function.LocalSet(WasmScratchLocal1);
}

inline void EmitClearFlags(CodeEmitter::FunctionEmitter& Function) {
  Function.I64Const(0);
  Function.LocalSet(WasmArithmeticResultLocal);
}

inline void EmitIsNaN(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize) {
  const bool IsF32 = ElementSize == IR::OpSize::i32Bit;
  const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
  const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64And();
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64Eq();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(FractionMask));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
}

inline void EmitIsDenormal(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize) {
  const bool IsF32 = ElementSize == IR::OpSize::i32Bit;
  const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
  const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64And();
  Function.I64Eqz();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(FractionMask));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
}

inline void EmitAddFlag(CodeEmitter::FunctionEmitter& Function, uint64_t Flag) {
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Const(static_cast<int64_t>(Flag));
  Function.I64Or();
  Function.LocalSet(WasmArithmeticResultLocal);
}

inline void EmitHostRoundBits(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize) {
  // RC=3 is the default truncate result; RC=0..2 replace it when selected.
  // ScratchLocal1 also carries DAZ, so mask it off when selecting RC.
  EmitRoundBits(Function, ElementSize, IR::RoundMode::TowardsZero);
  for (uint32_t Mode = 0; Mode < 3; ++Mode) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(3);
    Function.I64And();
    Function.I64Const(Mode);
    Function.I64Eq();
    Function.If();
    EmitRoundBits(Function, ElementSize, static_cast<IR::RoundMode>(Mode));
    Function.End();
  }
}

// Rounds one raw scalar from ScratchLocal0 to ScratchLocal2. ScratchLocal1 must
// contain EmitLoadControls output, and ArithmeticResultLocal accumulates new IE/PE
// bits across lanes. This helper does not publish MXCSR or deliver faults.
inline void EmitLane(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, IR::RoundMode Round, bool SuppressPrecision) {
  const bool IsF32 = ElementSize == IR::OpSize::i32Bit;
  const uint64_t QuietMask = IsF32 ? UINT64_C(0x00400000) : UINT64_C(0x0008000000000000);
  const uint64_t SignMask = IsF32 ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);

  EmitIsNaN(Function, ElementSize);
  Function.If();
  // Preserve NaN sign/payload and quiet signaling NaNs while raising IE.
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(QuietMask));
  Function.I64And();
  Function.I64Eqz();
  Function.If();
  EmitAddFlag(Function, InvalidFlag);
  Function.End();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(QuietMask));
  Function.I64Or();
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();

  // ROUND does not report DE. With DAZ set, subnormal inputs participate as
  // signed zero; otherwise round the original bits and report PE when changed.
  EmitIsDenormal(Function, ElementSize);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Const(DAZControl);
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
  Function.If();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(static_cast<int64_t>(SignMask));
  Function.I64And();
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();

  if (Round == IR::RoundMode::Host) {
    EmitHostRoundBits(Function, ElementSize);
  } else {
    Require(Round == IR::RoundMode::Nearest || Round == IR::RoundMode::NegInfinity || Round == IR::RoundMode::PosInfinity ||
              Round == IR::RoundMode::TowardsZero,
            "Wasm64 ROUND has unsupported round mode {}", static_cast<uint32_t>(Round));
    EmitRoundBits(Function, ElementSize, Round);
  }

  if (!SuppressPrecision) {
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Ne();
    Function.If();
    EmitAddFlag(Function, PrecisionFlag);
    Function.End();
  }
  Function.End();
  Function.End();
}
} // namespace FEXCore::CPU::Wasm64::FloatRoundOps
