// SPDX-License-Identifier: MIT
#pragma once

#include "X87UnaryEdgeState.h"

namespace FEXCore::CPU::X87BinaryEdge {

// Checks x87 basic arithmetic (FADD/FSUB/FMUL/FDIV) operand preconditions:
// 1. Unsupported encoding -> IE (+ ES/B if IM unmasked; Indefinite if IM masked).
// 2. Ordered denormal operand (unless FDIV-by-zero precedence) -> DE (+ ES/B if DM unmasked).
// Returns true if execution should stop before the arithmetic operation.
inline bool CheckBinaryArithmeticPreconditions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, bool LeftUnsupported,
                                               bool RightUnsupported, bool LeftDenormal, bool RightDenormal,
                                               bool LeftOrdered, bool RightOrdered, bool DivideByZeroPrecedence,
                                               bool& OutReturnIndefinite) noexcept {
  using namespace FEXCore::X86State;
  OutReturnIndefinite = false;
  if (LeftUnsupported || RightUnsupported) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
    OutReturnIndefinite = true;
    return true;
  }

  if (!DivideByZeroPrecedence && (LeftDenormal || RightDenormal) && LeftOrdered && RightOrdered) {
    Frame->State.flags[X87FLAG_DE_LOC] = 1;
    if ((FCW & 0x0002) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
  }
  return false;
}

} // namespace FEXCore::CPU::X87BinaryEdge
