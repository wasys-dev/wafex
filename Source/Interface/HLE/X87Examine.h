// SPDX-License-Identifier: MIT
#pragma once

#include "X87Extract.h"

namespace FEXCore::CPU {

struct X87ExamineResult {
  uint8_t Class; // C3:C2:C0.
  bool Negative; // C1.
};

namespace X87ExamineDetail {
enum : uint8_t {
  Unsupported = 0b000,
  NaN = 0b001,
  Normal = 0b010,
  Infinity = 0b011,
  Zero = 0b100,
  Empty = 0b101,
  Denormal = 0b110,
};
} // namespace X87ExamineDetail

constexpr X87ExamineResult EvaluateX87Examine(X87ExtractValue Input, bool Occupied) noexcept {
  using namespace X87ExamineDetail;
  const bool Negative = (Input.SignExponent & X87ExtractDetail::SignBit) != 0;
  if (!Occupied) {
    // The tag determines the class, but the physical register still supplies C1.
    return {Empty, Negative};
  }
  const uint16_t Exponent = Input.SignExponent & X87ExtractDetail::MaxExponent;
  if (Exponent == 0) {
    // FXAM classifies a pseudo-denormal as denormal, regardless of the integer bit.
    return {Input.Significand == 0 ? Zero : Denormal, Negative};
  }
  if ((Input.Significand & X87ExtractDetail::IntegerBit) == 0) {
    return {Unsupported, Negative};
  }
  if (Exponent == X87ExtractDetail::MaxExponent) {
    return {Input.Significand == X87ExtractDetail::IntegerBit ? Infinity : NaN, Negative};
  }
  return {Normal, Negative};
}

// Classify the represented binary64 value as if promoted to an x87 register.
// Every nonzero finite binary64 value is normal in the wider exponent range.
constexpr X87ExamineResult EvaluateX87ExamineBinary64(uint64_t Bits, bool Occupied) noexcept {
  using namespace X87ExamineDetail;
  constexpr uint64_t SignBit = uint64_t{1} << 63;
  constexpr uint64_t InfinityBits = 0x7ff0000000000000ULL;
  const bool Negative = (Bits & SignBit) != 0;
  if (!Occupied) {
    return {Empty, Negative};
  }
  const uint64_t Magnitude = Bits & ~SignBit;
  if (Magnitude >= InfinityBits) {
    return {Magnitude == InfinityBits ? Infinity : NaN, Negative};
  }
  return {Magnitude == 0 ? Zero : Normal, Negative};
}

} // namespace FEXCore::CPU
