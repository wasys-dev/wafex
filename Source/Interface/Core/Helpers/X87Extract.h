// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cstdint>

namespace FEXCore::CPU {

struct X87ExtractValue {
  uint64_t Significand;
  uint16_t SignExponent;
};

struct X87ExtractResult {
  X87ExtractValue Significand; // ST(0) after the push.
  X87ExtractValue Exponent;    // ST(1) after the push.
  uint16_t Raised;             // x87 FSW exception bits.
};

namespace X87ExtractDetail {
inline constexpr uint16_t SignBit = 0x8000;
inline constexpr uint16_t MaxExponent = 0x7fff;
inline constexpr int ExponentBias = 0x3fff;
inline constexpr uint64_t IntegerBit = uint64_t{1} << 63;
inline constexpr uint64_t QuietBit = uint64_t{1} << 62;
inline constexpr uint16_t Invalid = 0x01;
inline constexpr uint16_t Denormal = 0x02;
inline constexpr uint16_t DivideByZero = 0x04;

// FXTRACT's unbiased exponent fits in [-16445, 16383]. Its integer value
// converts exactly to ext80 in every rounding and precision mode.
constexpr X87ExtractValue EncodeExponent(int Exponent) noexcept {
  if (Exponent == 0) {
    return {0, 0};
  }
  const bool Negative = Exponent < 0;
  const uint64_t Magnitude = static_cast<uint64_t>(Negative ? -Exponent : Exponent);
  const int Shift = std::countl_zero(Magnitude);
  const auto SignExponent = static_cast<uint16_t>((Negative ? SignBit : 0) | (ExponentBias + 63 - Shift));
  return {Magnitude << Shift, SignExponent};
}
} // namespace X87ExtractDetail

// Evaluate the masked results for a nonempty ST(0) and an available stack
// slot. The caller handles stack faults, masks, status, and result commit.
constexpr X87ExtractResult EvaluateX87Extract(X87ExtractValue Input) noexcept {
  using namespace X87ExtractDetail;
  const uint16_t Sign = Input.SignExponent & SignBit;
  const uint16_t Exponent = Input.SignExponent & MaxExponent;
  if (Exponent == 0) {
    if (Input.Significand == 0) {
      const X87ExtractValue NegativeInfinity {IntegerBit, SignBit | MaxExponent};
      return {Input, NegativeInfinity, DivideByZero};
    }
    // Pseudo-denormals (integer bit set at exponent zero) require the same
    // denormal exception and use the minimum normal's unbiased exponent.
    const int Shift = std::countl_zero(Input.Significand);
    return {{Input.Significand << Shift, static_cast<uint16_t>(Sign | ExponentBias)},
            EncodeExponent(1 - ExponentBias - Shift), Denormal};
  }

  if ((Input.Significand & IntegerBit) == 0) {
    const X87ExtractValue Indefinite {IntegerBit | QuietBit, SignBit | MaxExponent};
    return {Indefinite, Indefinite, Invalid};
  }
  if (Exponent == MaxExponent) {
    if (Input.Significand == IntegerBit) {
      return {Input, {IntegerBit, MaxExponent}, 0};
    }
    const X87ExtractValue QuietNaN {Input.Significand | QuietBit, Input.SignExponent};
    return {QuietNaN, QuietNaN, (Input.Significand & QuietBit) == 0 ? Invalid : uint16_t{0}};
  }

  return {{Input.Significand, static_cast<uint16_t>(Sign | ExponentBias)}, EncodeExponent(Exponent - ExponentBias), 0};
}

} // namespace FEXCore::CPU
