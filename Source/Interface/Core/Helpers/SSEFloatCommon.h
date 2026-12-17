// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEFloat.h"

#include <FEXCore/Utils/LogManager.h>

extern "C" {
#include <SoftFloat-3e/platform.h>
#include <SoftFloat-3e/softfloat.h>
}

namespace FEXCore::CPU::SSEFloatDetail {
inline softfloat_state FinalRoundingState(uint32_t MXCSR) {
  softfloat_state State {};
  State.detectTininess = softfloat_tininess_beforeRounding;
  State.roundingPrecision = 80;
  switch ((MXCSR >> 13) & 3) {
  case 0: State.roundingMode = softfloat_round_near_even; break;
  case 1: State.roundingMode = softfloat_round_min; break;
  case 2: State.roundingMode = softfloat_round_max; break;
  case 3: State.roundingMode = softfloat_round_minMag; break;
  }
  return State;
}

inline uint32_t MXCSRFlags(uint8_t Flags) {
  uint32_t Result = 0;
  if (Flags & softfloat_flag_invalid) Result |= 1;
  if (Flags & softfloat_flag_infinite) Result |= 4;
  if (Flags & softfloat_flag_overflow) Result |= 8;
  if (Flags & softfloat_flag_underflow) Result |= 16;
  if (Flags & softfloat_flag_inexact) Result |= 32;
  return Result;
}

inline float128_t Intermediate(softfloat_state& State, WasmSSEOperation Operation, float128_t Left, float128_t Right) {
  switch (Operation) {
  case WasmSSEOperation::Add: return f128_add(&State, Left, Right);
  case WasmSSEOperation::Subtract: return f128_sub(&State, Left, Right);
  case WasmSSEOperation::Multiply: return f128_mul(&State, Left, Right);
  case WasmSSEOperation::Divide: return f128_div(&State, Left, Right);
  case WasmSSEOperation::SquareRoot: return f128_sqrt(&State, Left);
  }
  ERROR_AND_DIE_FMT("Invalid Wasm SSE arithmetic operation {}", static_cast<uint32_t>(Operation));
}
}
