// SPDX-License-Identifier: MIT
#pragma once

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Utils/LogManager.h>

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
// Inputs are zero-extended to Width bits before this helper is called. The
// helper leaves those input locals untouched, writes the truncated arithmetic
// result to ResultLocal, and leaves the packed NZCV flags on the operand stack.
inline void EmitAddSubNZCV(CodeEmitter::FunctionEmitter& Function, uint32_t Width, bool Subtract,
                           uint32_t LeftLocal, uint32_t RightLocal, uint32_t ResultLocal) {
  if (Width != 8 && Width != 16 && Width != 32 && Width != 64) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub flags require width 8, 16, 32, or 64, got {}", Width);
  }
  if (ResultLocal == LeftLocal || ResultLocal == RightLocal) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub result local must not alias either input local");
  }

  Function.LocalGet(LeftLocal);
  Function.LocalGet(RightLocal);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  if (Width < 64) {
    const uint64_t WidthMask = (uint64_t {1} << Width) - 1;
    Function.I64Const(static_cast<int64_t>(WidthMask));
    Function.I64And();
  }
  Function.LocalSet(ResultLocal);

  // N = result[Width - 1].
  Function.LocalGet(ResultLocal);
  Function.I64Const(Width - 1);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Const(31);
  Function.I64Shl();

  // Z = (result == 0).
  Function.LocalGet(ResultLocal);
  Function.I64Eqz();
  Function.I64ExtendI32U();
  Function.I64Const(30);
  Function.I64Shl();
  Function.I64Or();

  // C is ARM's no-borrow bit for subtraction and carry-out for addition.
  if (Subtract) {
    Function.LocalGet(LeftLocal);
    Function.LocalGet(RightLocal);
    Function.I64GeU();
  } else {
    Function.LocalGet(ResultLocal);
    Function.LocalGet(LeftLocal);
    Function.I64LtU();
  }
  Function.I64ExtendI32U();
  Function.I64Const(29);
  Function.I64Shl();
  Function.I64Or();

  // V = ((left ^ right) & (left ^ result))[sign] for SUB, with the first
  // term complemented for ADD.
  Function.LocalGet(LeftLocal);
  Function.LocalGet(RightLocal);
  Function.I64Xor();
  if (!Subtract) {
    Function.I64Const(-1);
    Function.I64Xor();
  }
  Function.LocalGet(LeftLocal);
  Function.LocalGet(ResultLocal);
  Function.I64Xor();
  Function.I64And();
  Function.I64Const(Width - 1);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Const(28);
  Function.I64Shl();
  Function.I64Or();
}
} // namespace FEXCore::CPU::Wasm64
