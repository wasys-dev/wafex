// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SSEHalf.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU {
namespace {
  constexpr uint32_t MXCSRInvalid = 1U << 0;
  constexpr uint32_t MXCSRDenormal = 1U << 1;
  constexpr uint32_t MXCSRDAZ = 1U << 6;

  constexpr uint32_t F32SignMask = 0x80000000U;
  constexpr uint32_t F32ExponentMask = 0x7f800000U;
  constexpr uint32_t F32FractionMask = 0x007fffffU;
  constexpr uint32_t F32QuietNaNMask = 0x00400000U;

  constexpr uint16_t F16SignMask = 0x8000U;
  constexpr uint16_t F16ExponentMask = 0x7c00U;
  constexpr uint16_t F16FractionMask = 0x03ffU;
  constexpr uint16_t F16QuietNaNMask = 0x0200U;

  [[noreturn]] void UnknownDirection(uint32_t Direction) {
    ERROR_AND_DIE_FMT("Unknown Wasm SSE half-conversion direction {}", Direction);
  }

  [[noreturn]] void InvalidRoundingMode(uint32_t RoundingMode) {
    ERROR_AND_DIE_FMT("Invalid Wasm SSE half-conversion rounding mode {}", RoundingMode);
  }

  uint32_t ApplyUnmaskedExceptionPriority(uint32_t MXCSR, uint32_t Flags) {
    constexpr uint32_t StatusFlags[] = {1U << 0, 1U << 1, 1U << 2, 1U << 3, 1U << 4, 1U << 5};
    for (uint32_t Index = 0; Index < 6; ++Index) {
      if ((Flags & StatusFlags[Index]) != 0 && (MXCSR & (1U << (Index + 7))) == 0) {
        const uint32_t LowerPriorityFlags = 0x3fU & ~((1U << (Index + 1)) - 1);
        return Flags & ~LowerPriorityFlags;
      }
    }
    return Flags;
  }

  bool ShouldRoundIncrement(uint32_t RoundingMode, bool Negative, uint64_t Remainder, uint64_t Halfway, bool OddSignificand,
                            bool AllowNearestEven) {
    switch (RoundingMode) {
    case 0: // nearest, ties to even
      return AllowNearestEven && (Remainder > Halfway || (Remainder == Halfway && OddSignificand));
    case 1: return Negative;  // toward -infinity
    case 2: return !Negative; // toward +infinity
    case 3: return false;     // toward zero
    default: InvalidRoundingMode(RoundingMode);
    }
  }

  bool IsF32Subnormal(uint32_t Bits) {
    return (Bits & F32ExponentMask) == 0 && (Bits & F32FractionMask) != 0;
  }

  bool IsF32NaN(uint32_t Bits) {
    return (Bits & F32ExponentMask) == F32ExponentMask && (Bits & F32FractionMask) != 0;
  }

  bool IsF32SignalingNaN(uint32_t Bits) {
    return IsF32NaN(Bits) && (Bits & F32QuietNaNMask) == 0;
  }

  uint32_t ConvertHalfToSingle(uint16_t Bits, uint32_t& NewFlags) {
    const uint16_t Exponent = Bits & F16ExponentMask;
    const uint16_t Fraction = Bits & F16FractionMask;
    const uint32_t Sign = static_cast<uint32_t>(Bits & F16SignMask) << 16;

    if (Exponent == F16ExponentMask && Fraction != 0) {
      // F16C widens and quiets NaNs while preserving the sign and payload.
      const uint32_t Payload = (static_cast<uint32_t>(Fraction) << 13) | F32QuietNaNMask;
      if ((Fraction & F16QuietNaNMask) == 0) {
        NewFlags |= MXCSRInvalid;
      }
      return Sign | F32ExponentMask | Payload;
    }
    if (Exponent == F16ExponentMask) {
      return Sign | F32ExponentMask;
    }

    if (Exponent == 0) {
      if (Fraction == 0) {
        return Sign;
      }

      // A half subnormal is exact in binary32. Normalize its ten-bit fraction
      // directly; this avoids depending on the unimplemented F16 SoftFloat
      // conversion entry points in the current runtime library.
      const unsigned HighestBit = 31U - std::countl_zero(static_cast<uint32_t>(Fraction));
      const uint32_t Exponent32 = HighestBit + (127U - 24U);
      const uint32_t Normalized = static_cast<uint32_t>(Fraction) << (23U - HighestBit);
      return Sign | (Exponent32 << 23) | (Normalized & F32FractionMask);
    }

    const uint32_t Exponent32 = static_cast<uint32_t>((Exponent >> 10) + 112U);
    return Sign | (Exponent32 << 23) | (static_cast<uint32_t>(Fraction) << 13);
  }

  uint16_t ConvertSingleToHalf(uint32_t Bits, uint32_t RoundingMode, uint32_t MXCSR, uint32_t& NewFlags) {
    const uint32_t FloatExponentBits = Bits & F32ExponentMask;
    const uint32_t FloatFraction = Bits & F32FractionMask;
    const uint16_t Sign = static_cast<uint16_t>((Bits & F32SignMask) >> 16);

    if (FloatExponentBits == F32ExponentMask && FloatFraction != 0) {
      // The conversion truncates the payload to the half fraction width and
      // always sets the half quiet bit. Only an sNaN raises invalid.
      const uint16_t Payload = static_cast<uint16_t>((FloatFraction >> 13) & F16FractionMask) | F16QuietNaNMask;
      if (IsF32SignalingNaN(Bits)) {
        NewFlags |= MXCSRInvalid;
      }
      return Sign | F16ExponentMask | Payload;
    }
    if (FloatExponentBits == F32ExponentMask) {
      return Sign | F16ExponentMask;
    }

    if (IsF32Subnormal(Bits)) {
      if (MXCSR & MXCSRDAZ) {
        return Sign;
      } else {
        // Native F16C reports a denormal operand for a subnormal f32 input.
        NewFlags |= MXCSRDenormal;
      }
    }

    const uint32_t ExponentField = FloatExponentBits >> 23;
    const uint32_t Fraction = FloatFraction;
    const int Exponent = ExponentField == 0 ? -126 : static_cast<int>(ExponentField) - 127;
    const uint64_t Significand = ExponentField == 0 ? Fraction : (uint64_t {1} << 23) | Fraction;

    if (Significand == 0) {
      return Sign;
    }

    // F16C VCVTPS2PH ignores MXCSR.FTZ. For binary32 subnormals the exponent
    // is -126 and the significand has no implicit leading one.
    const bool TinyBeforeRounding = Exponent < -14;
    if (Exponent > 15) {
      NewFlags |= (1U << 3) | (1U << 5); // OE | PE
      const bool RoundToInfinity = RoundingMode == 0 || (RoundingMode == 1 && Sign != 0) || (RoundingMode == 2 && Sign == 0);
      return Sign | (RoundToInfinity ? F16ExponentMask : 0x7bffU);
    }

    const unsigned Shift = Exponent < -14 ? static_cast<unsigned>(-Exponent - 1) : 13U;
    uint64_t RoundedSignificand = 0;
    bool Inexact = false;
    uint64_t Remainder = 0;
    uint64_t Halfway = 0;
    if (Shift == 0) {
      RoundedSignificand = Significand;
    } else if (Shift < 64) {
      RoundedSignificand = Significand >> Shift;
      const uint64_t RemainderMask = (uint64_t {1} << Shift) - 1;
      Remainder = Significand & RemainderMask;
      Inexact = Remainder != 0;
      Halfway = uint64_t {1} << (Shift - 1);
    } else {
      Inexact = Significand != 0;
      Remainder = Significand;
    }

    bool Increment = false;
    if (Inexact) {
      Increment = ShouldRoundIncrement(RoundingMode, Sign != 0, Remainder, Halfway, (RoundedSignificand & 1) != 0, Shift < 64);
    }
    if (Increment) {
      ++RoundedSignificand;
    }

    if (Inexact) {
      NewFlags |= 1U << 5; // PE
    }

    bool TinyAfterPrecisionRounding = TinyBeforeRounding;
    if (TinyBeforeRounding) {
      // Intel's underflow decision uses a precision-rounded 11-bit
      // significand before the exponent is clamped into binary16's subnormal
      // range. This is only for exception classification: the final result
      // below is still rounded once directly from the original binary32 bits.
      uint64_t PrecisionSignificand = Significand >> 13;
      const uint64_t PrecisionRemainder = Significand & 0x1fffU;
      const bool PrecisionIncrement =
        PrecisionRemainder != 0 &&
        ShouldRoundIncrement(RoundingMode, Sign != 0, PrecisionRemainder, 0x1000U, (PrecisionSignificand & 1) != 0, true);

      int PrecisionExponent = Exponent;
      if (PrecisionIncrement && ++PrecisionSignificand == 0x800U) {
        PrecisionSignificand = 0x400U;
        ++PrecisionExponent;
      }
      TinyAfterPrecisionRounding = PrecisionExponent < -14;
    }

    // Unmasked UM=0 reports underflow on tininess even when the subnormal result
    // is exact (e.g., 2^-24 -> 0x0001). Masked UM=1 requires tininess && inexact.
    const bool UnderflowUnmasked = (MXCSR & (1U << 11)) == 0;
    if (TinyAfterPrecisionRounding && (Inexact || UnderflowUnmasked)) {
      NewFlags |= 1U << 4; // UE
    }

    if (Exponent >= -14) {
      if (RoundedSignificand >= 0x800U) {
        if (Exponent == 15) {
          NewFlags |= (1U << 3) | (1U << 5); // OE | PE
          return Sign | F16ExponentMask;
        }
        return Sign | (static_cast<uint16_t>(Exponent + 16) << 10);
      }
      return Sign | (static_cast<uint16_t>(Exponent + 15) << 10) | (static_cast<uint16_t>(RoundedSignificand) & F16FractionMask);
    }

    if (RoundedSignificand >= 0x400U) {
      return Sign | 0x0400U;
    }
    return Sign | static_cast<uint16_t>(RoundedSignificand);
  }

  WasmSSEResult MakeResult(uint64_t ResultBits, uint32_t NewFlags) {
    return std::bit_cast<WasmSSEResult>(std::array<uint64_t, 2> {ResultBits, NewFlags});
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult WafexSSEHalfConvert(FEXCore::Core::CpuStateFrame* Frame, uint32_t Direction,
                                                                      uint32_t RoundingMode, uint64_t InputBits) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("WafexSSEHalfConvert called without a CPU state frame");
  }
  if (Direction > static_cast<uint32_t>(WasmSSEHalfDirection::F32ToF16)) {
    UnknownDirection(Direction);
  }
  if (RoundingMode > 3) {
    InvalidRoundingMode(RoundingMode);
  }

  uint32_t NewFlags = 0;
  uint64_t ResultBits = 0;
  if (Direction == static_cast<uint32_t>(WasmSSEHalfDirection::F16ToF32)) {
    ResultBits = ConvertHalfToSingle(static_cast<uint16_t>(InputBits), NewFlags);
  } else {
    ResultBits = ConvertSingleToHalf(static_cast<uint32_t>(InputBits), RoundingMode, Frame->State.mxcsr, NewFlags);
  }

  const uint32_t PreFilteredFlags = NewFlags;
  NewFlags = ApplyUnmaskedExceptionPriority(Frame->State.mxcsr, NewFlags);
  // x86 F16C VCVTPS2PH preserves PE alongside unmasked OE/UE when the
  // underlying f32 input is subnormal or drops bits in the low-13 significand.
  if (Direction == static_cast<uint32_t>(WasmSSEHalfDirection::F32ToF16) &&
      (PreFilteredFlags & (1U << 5)) != 0 &&
      (NewFlags & ((1U << 3) | (1U << 4))) != 0 &&
      ((NewFlags & ((~(Frame->State.mxcsr >> 7)) & 0x7U)) == 0)) {
    const uint32_t Bits = static_cast<uint32_t>(InputBits);
    const uint32_t ExpBits = Bits & F32ExponentMask;
    const uint32_t FracBits = Bits & F32FractionMask;
    if ((ExpBits == 0 && FracBits != 0) || (ExpBits != 0 && ExpBits != F32ExponentMask && (FracBits & 0x1fffU) != 0)) {
      NewFlags |= 1U << 5;
    }
  }
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(ResultBits, NewFlags);
}
} // namespace FEXCore::CPU
