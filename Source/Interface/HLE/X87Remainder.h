// SPDX-License-Identifier: MIT
#pragma once

#include "X87Extract.h"

namespace FEXCore::CPU {
struct X87RemainderResult {
  X87ExtractValue Value;
  uint8_t QuotientLow; // Valid on completion. x87 reports the quotient magnitude.
  bool Partial;
  bool OperandDenormal;
};

namespace X87RemainderDetail {
using namespace X87ExtractDetail;

struct NormalizedMagnitude {
  uint64_t Significand;
  int Exponent;
};

constexpr NormalizedMagnitude Normalize(X87ExtractValue Value) noexcept {
  const int Field = Value.SignExponent & MaxExponent;
  const int Shift = std::countl_zero(Value.Significand);
  return {Value.Significand << Shift, (Field ? Field : 1) - ExponentBias - Shift};
}

// Magnitude is measured in units of 2^(BaseExponent - 63). Every exact
// nonzero remainder is a multiple of the smallest ext80 subnormal.
constexpr X87ExtractValue Encode(uint64_t Magnitude, int BaseExponent, uint16_t Sign) noexcept {
  if (Magnitude == 0) {
    return {0, Sign};
  }
  const int Shift = std::countl_zero(Magnitude);
  const int Exponent = BaseExponent - Shift;
  constexpr int MinExponent = 1 - ExponentBias;
  const uint64_t Significand = Magnitude << Shift;
  if (Exponent < MinExponent) {
    const int ShiftDown = MinExponent - Exponent;
    if (ShiftDown >= 64) {
      return {0, Sign};
    }
    return {Significand >> ShiftDown, Sign};
  }
  return {Significand, static_cast<uint16_t>(Sign | (Exponent + ExponentBias))};
}

constexpr bool IsDenormal(X87ExtractValue Value) noexcept {
  return (Value.SignExponent & MaxExponent) == 0 && Value.Significand != 0;
}
} // namespace X87RemainderDetail

// The operands are supported finite ext80 encodings, and the divisor is
// nonzero. The caller handles exception masks, stack state, and status flags.
// Nearest selects FPREM1, which is independent of FCW rounding and precision.
constexpr X87RemainderResult EvaluateFiniteX87Remainder(X87ExtractValue Dividend, X87ExtractValue Divisor,
                                                        bool Nearest) noexcept {
  using namespace X87RemainderDetail;
  const uint16_t Sign = Dividend.SignExponent & SignBit;
  const bool Denormal = IsDenormal(Dividend) || IsDenormal(Divisor);
  if (Dividend.Significand == 0) {
    return {{0, Sign}, 0, false, Denormal};
  }
  const auto X = Normalize(Dividend);
  const auto Y = Normalize(Divisor);
  const int Difference = X.Exponent - Y.Exponent;
  using Wide = unsigned __int128;

  if (Difference < 0) {
    // Only a gap of one can put a magnitude below one but above one half.
    // At exactly one half the even quotient is zero.
    if (Nearest && Difference == -1 && X.Significand > Y.Significand) {
      const auto Magnitude = static_cast<uint64_t>(Wide{2} * Y.Significand - X.Significand);
      return {Encode(Magnitude, X.Exponent, Sign ^ SignBit), 1, false, Denormal};
    }
    return {Encode(X.Significand, X.Exponent, Sign), 0, false, Denormal};
  }

  const bool Partial = Difference >= 64;
  // Any reduction of 32..63 bits is allowed. Removing a quotient scaled by a
  // multiple of 32 bits preserves final quotient parity and the low three bits.
  const int Shift = Partial ? 32 + Difference % 32 : Difference;
  const Wide Numerator = Wide{X.Significand} << Shift;
  const Wide Quotient = Numerator / Y.Significand;
  uint64_t Magnitude = static_cast<uint64_t>(Numerator % Y.Significand);
  if (Partial) {
    return {Encode(Magnitude, X.Exponent - Shift, Sign), 0, true, Denormal};
  }

  uint8_t QuotientLow = static_cast<uint8_t>(Quotient & 7);
  uint16_t ResultSign = Sign;
  if (Nearest) {
    const Wide Twice = Wide{2} * Magnitude;
    if (Twice > Y.Significand || (Twice == Y.Significand && (QuotientLow & 1))) {
      Magnitude = Y.Significand - Magnitude;
      QuotientLow = (QuotientLow + 1) & 7;
      ResultSign ^= SignBit;
    }
  }
  return {Encode(Magnitude, Y.Exponent, ResultSign), QuotientLow, false, Denormal};
}
} // namespace FEXCore::CPU
