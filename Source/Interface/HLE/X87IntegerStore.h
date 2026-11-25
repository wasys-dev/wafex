// SPDX-License-Identifier: MIT
#pragma once

#include "X87Extract.h"

namespace FEXCore::CPU {

enum class X87IntegerStoreSize : uint8_t {
  Bits16 = 16,
  Bits32 = 32,
  Bits64 = 64,
};

struct X87IntegerStoreResult {
  uint64_t Bits; // Two's-complement result, masked to the store width.
  uint16_t Raised; // x87 FSW exception bits.
  bool C1;
};

// Evaluate the masked result from an occupied full-precision x87 register.
// FIST/FISTP use FCW.RC, while FISTTP truncates independently of FCW.RC.
// The caller handles stack faults, masks, and memory/stack commit order.
constexpr X87IntegerStoreResult EvaluateX87IntegerStore(X87ExtractValue Input, X87IntegerStoreSize Size,
                                                         uint16_t ControlWord, bool Truncate) noexcept {
  using namespace X87ExtractDetail;
  constexpr uint16_t Precision = 0x20;
  const unsigned Width = static_cast<unsigned>(Size);
  const uint64_t Limit = uint64_t{1} << (Width - 1);
  const X87IntegerStoreResult InvalidResult {Limit, Invalid, false};
  const uint16_t Exponent = Input.SignExponent & MaxExponent;
  if (Exponent == MaxExponent || (Exponent != 0 && (Input.Significand & IntegerBit) == 0)) {
    return InvalidResult;
  }
  if (Input.Significand == 0) {
    return {0, 0, false};
  }

  // Values with a true zero exponent field (including pseudo-denormals) are
  // much smaller than a half-unit. These stores report PE, with no DE.
  const int UnbiasedExponent = (Exponent == 0 ? 1 : Exponent) - ExponentBias;
  if (UnbiasedExponent >= static_cast<int>(Width)) {
    return InvalidResult;
  }

  uint64_t Magnitude = 0;
  uint64_t Fraction = 0;
  // Align the fractional remainder so bit 63 represents one half. Values
  // below 0.5 with no whole part only need a nonzero marker for directed RC.
  if (UnbiasedExponent < 0) {
    Fraction = UnbiasedExponent == -1 ? Input.Significand : 1;
  } else {
    const int Shift = 63 - UnbiasedExponent;
    Magnitude = Input.Significand >> Shift;
    if (Shift != 0) {
      Fraction = Input.Significand << (64 - Shift);
    }
  }

  const bool Negative = (Input.SignExponent & SignBit) != 0;
  bool Increment = false;
  if (Fraction != 0 && !Truncate) {
    switch ((ControlWord >> 10) & 3) {
    case 0: Increment = Fraction > IntegerBit || (Fraction == IntegerBit && (Magnitude & 1) != 0); break;
    case 1: Increment = Negative; break;
    case 2: Increment = !Negative; break;
    default: break; // Toward zero.
    }
  }
  Magnitude += Increment;
  if (Magnitude > (Negative ? Limit : Limit - 1)) {
    // A rounded result outside the signed range signals only invalid.
    return InvalidResult;
  }

  const uint64_t Mask = Limit | (Limit - 1);
  const uint64_t Bits = (Negative ? uint64_t{0} - Magnitude : Magnitude) & Mask;
  return {Bits, Fraction != 0 ? Precision : uint16_t{0}, Increment};
}

} // namespace FEXCore::CPU
