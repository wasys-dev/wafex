// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <cstdint>

namespace FEXCore::CPU::X87UnaryEdge {

inline constexpr uint16_t SignBit = 0x8000;
inline constexpr uint16_t MaxExponent = 0x7fff;
inline constexpr uint64_t IntegerBit = uint64_t {1} << 63;

inline bool SignalUnmaskedX87Flags(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW) noexcept {
  using namespace FEXCore::X86State;
  unsigned Raised = 0;
  for (unsigned Bit = 0; Bit < 6; ++Bit) {
    if (Frame->State.flags[X87FLAG_IE_LOC + Bit] != 0) {
      Raised |= (1u << Bit);
    }
  }
  if ((Raised & ~FCW) != 0) {
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
    return true;
  }
  return false;
}

// Checks x87 unary operand preconditions (unsupported encoding -> IE, denormal -> DE).
// Returns true if execution should abort early (either unsupported or unmasked DE).
inline bool CheckUnaryOperandPreconditions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint16_t SignExp,
                                           uint64_t Significand, bool& OutUnsupported) noexcept {
  using namespace FEXCore::X86State;
  OutUnsupported = false;
  const uint16_t Exponent = SignExp & MaxExponent;
  if (Exponent != 0 && (Significand & IntegerBit) == 0) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
    }
    OutUnsupported = true;
    return true;
  }
  if (Exponent == 0 && Significand != 0) {
    Frame->State.flags[X87FLAG_DE_LOC] = 1;
    if ((FCW & 0x0002) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
  }
  return false;
}

// Maps SoftFloat-3e exceptionFlags (inexact=1, underflow=2, overflow=4,
// infinite=8, invalid=16) to sticky x87 FSW flags and ES/B if any raised bit
// is unmasked in FCW. Idempotent with ScopedSoftFloatState on wasm64 and
// ensures host builds (e.g. WasmIRProbe) also record ZE/OE/UE/PE.
// Intel SDM Vol. 1 §4.9.1.5: unmasked underflow (UM=0) raises UE (+ ES/B)
// whenever a finite result is a nonzero subnormal, even when exact (PE=0).
// Masked UM=1 requires tininess AND inexactness (already set by SoftFloat-3e).
inline uint8_t WithUnmaskedSubnormalUnderflow(uint16_t FCW, uint8_t SoftFloatFlags, uint16_t SignExp,
                                               uint64_t Significand) noexcept {
  if ((FCW & 0x0010u) == 0 && (SignExp & MaxExponent) == 0 && Significand != 0 &&
      (SoftFloatFlags & (16u | 8u | 4u)) == 0) {
    return static_cast<uint8_t>(SoftFloatFlags | 2u);
  }
  return SoftFloatFlags;
}

inline bool SignalSoftFloatUnmasked(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint8_t SoftFloatFlags) noexcept {
  using namespace FEXCore::X86State;
  uint16_t X87MaskBits = 0;
  if ((SoftFloatFlags & 16u) != 0) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    X87MaskBits |= 0x0001u;
  }
  if ((SoftFloatFlags & 8u) != 0) {
    Frame->State.flags[X87FLAG_ZE_LOC] = 1;
    X87MaskBits |= 0x0004u;
  }
  if ((SoftFloatFlags & 4u) != 0) {
    Frame->State.flags[X87FLAG_OE_LOC] = 1;
    X87MaskBits |= 0x0008u;
  }
  if ((SoftFloatFlags & 2u) != 0) {
    Frame->State.flags[X87FLAG_UE_LOC] = 1;
    X87MaskBits |= 0x0010u;
  }
  if ((SoftFloatFlags & 1u) != 0) {
    Frame->State.flags[X87FLAG_PE_LOC] = 1;
    X87MaskBits |= 0x0020u;
  }
  if ((X87MaskBits & ~FCW) != 0) {
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
    return true;
  }
  return false;
}

} // namespace FEXCore::CPU::X87UnaryEdge
