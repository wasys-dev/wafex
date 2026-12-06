// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libm
$end_info$
*/

#define _GNU_SOURCE 1
#include <bit>
#include <errno.h>
#include <float.h>
#include <limits>
#include <stdint.h>
#include <math.h>

#include "common/Guest.h"

#include "thunkgen_guest_libm.inl"

namespace {
// SysV x86-64 stores the 80-bit x87 value in the first ten bytes of the
// long double slot. Keep the padding out of all bit operations.
struct __attribute__((packed)) X87Encoding {
  uint64_t Significand;
  uint16_t SignExponent;
};

static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384);
static_assert(sizeof(X87Encoding) == 10 && __builtin_offsetof(X87Encoding, SignExponent) == 8);

constexpr uint16_t X87Sign = 0x8000;
constexpr uint16_t X87Exponent = 0x7fff;
constexpr uint64_t X87IntegerBit = uint64_t{1} << 63;
constexpr uint64_t X87QuietBit = uint64_t{1} << 62;

X87Encoding ReadX87Encoding(const long double& Value) noexcept {
  X87Encoding Raw;
  __builtin_memcpy(&Raw, &Value, sizeof(Raw));
  return Raw;
}

long double WithX87Sign(X87Encoding Raw, uint16_t Sign) noexcept {
  Raw.SignExponent = (Raw.SignExponent & X87Exponent) | Sign;
  long double Result;
  // Return through ST(0) without arithmetic or conversion to binary64.
  __asm__("fldt %1" : "=t"(Result) : "m"(Raw));
  return Result;
}

void CheckX87OperandForDomain(const long double& Value, X87Encoding Raw) noexcept;

long double StepX87Adjacent(long double Value, bool TowardNegative) noexcept {
  auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  uint16_t Exponent = Raw.SignExponent & X87Exponent;
  if (Exponent == X87Exponent && (Raw.Significand & ~X87IntegerBit) != 0) {
    // Step down reflects through zero. The reflection also negates the
    // indefinite NaN returned by x87 for an unsupported encoding.
    if (TowardNegative) {
      __asm__ volatile("fchs\n\tfadd %%st(0), %%st\n\tfchs" : "+t"(Value));
    } else {
      __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value));
    }
    return Value;
  }
  if (Exponent == 0 && Raw.Significand == 0) {
    return WithX87Sign({1, 0}, TowardNegative ? X87Sign : 0);
  }

  const bool AwayFromZero = (Sign != 0) == TowardNegative;
  if (AwayFromZero) {
    // glibc's infinity comparison may raise x87 operand exceptions even
    // when the raw encoding is not infinity.
    if (Exponent != 0 && (Raw.Significand & X87IntegerBit) == 0) {
      __asm__ volatile("fldt %0\n\tfadd %%st(0), %%st\n\tfstp %%st(0)" : : "m"(Value) : "st");
    } else {
      CheckX87OperandForDomain(Value, Raw);
    }
    if (Exponent == X87Exponent && Raw.Significand == X87IntegerBit) {
      return Value;
    }
    ++Raw.Significand;
    if (Raw.Significand == 0 || (Exponent == 0 && Raw.Significand == X87IntegerBit)) {
      ++Exponent;
      Raw.Significand = X87IntegerBit;
    }
  } else {
    const bool PreviousBinade = Exponent != 0 && Raw.Significand <= X87IntegerBit &&
                                static_cast<uint32_t>(Raw.Significand) == 0;
    --Raw.Significand;
    if (PreviousBinade) {
      --Exponent;
      if (Exponent != 0) {
        Raw.Significand |= X87IntegerBit;
      }
    }
  }
  Raw.SignExponent = Exponent;
  return WithX87Sign(Raw, Sign);
}

bool X87MagnitudeBeforeOrEqual(X87Encoding Left, X87Encoding Right) noexcept {
  const uint16_t LeftExponent = Left.SignExponent & X87Exponent;
  const uint16_t RightExponent = Right.SignExponent & X87Exponent;
  // glibc orders raw exponent and significand together, including the
  // explicit integer bit. Pseudo-denormals retain distinct positions.
  return LeftExponent == RightExponent ? Left.Significand <= Right.Significand : LeftExponent < RightExponent;
}

bool X87BeforeOrEqual(X87Encoding Left, X87Encoding Right) noexcept {
  const bool LeftNegative = (Left.SignExponent & X87Sign) != 0;
  const bool RightNegative = (Right.SignExponent & X87Sign) != 0;
  if (LeftNegative != RightNegative) {
    return LeftNegative;
  }
  return LeftNegative ? X87MagnitudeBeforeOrEqual(Right, Left) : X87MagnitudeBeforeOrEqual(Left, Right);
}

bool X87OperandUnordered(X87Encoding Value) noexcept {
  const uint16_t Exponent = Value.SignExponent & X87Exponent;
  return (Exponent != 0 && (Value.Significand & X87IntegerBit) == 0) ||
         (Exponent == X87Exponent && Value.Significand != X87IntegerBit);
}

bool X87IsQuietNaN(X87Encoding Value) noexcept {
  return (Value.SignExponent & X87Exponent) == X87Exponent &&
         (Value.Significand & X87IntegerBit) != 0 &&
         (Value.Significand & ~X87IntegerBit) != 0 &&
         (Value.Significand & X87QuietBit) != 0;
}

bool X87IsCanonical(X87Encoding Value) noexcept {
  const uint16_t Exponent = Value.SignExponent & X87Exponent;
  const bool IntegerBit = (Value.Significand & X87IntegerBit) != 0;
  // The explicit integer bit is clear only in canonical zero/subnormal values.
  return Exponent == 0 ? !IntegerBit : IntegerBit;
}

bool X87IsSignalingNaN(X87Encoding Value) noexcept {
  const uint16_t Exponent = Value.SignExponent & X87Exponent;
  return Exponent == X87Exponent &&
         (Value.Significand & X87IntegerBit) != 0 &&
         (Value.Significand & X87QuietBit) == 0 &&
         Value.Significand != X87IntegerBit;
}

template<bool Maximum>
long double X87FloatingExtremum(const long double& Left, const long double& Right) noexcept {
  const auto LeftRaw = ReadX87Encoding(Left);
  const auto RightRaw = ReadX87Encoding(Right);
  const bool LeftUnordered = X87OperandUnordered(LeftRaw);
  const bool RightUnordered = X87OperandUnordered(RightRaw);
  const bool LeftQuietNaN = X87IsQuietNaN(LeftRaw);
  const bool RightQuietNaN = X87IsQuietNaN(RightRaw);

  // glibc selects the numeric operand when the other is a quiet NaN.
  // The binary80 encoding identifies this case before comparison.
  if (LeftQuietNaN && !RightUnordered) {
    CheckX87OperandForDomain(Right, RightRaw);
    return WithX87Sign(RightRaw, RightRaw.SignExponent & X87Sign);
  }
  if (RightQuietNaN && !LeftUnordered) {
    CheckX87OperandForDomain(Left, LeftRaw);
    return WithX87Sign(LeftRaw, LeftRaw.SignExponent & X87Sign);
  }

  if (!LeftUnordered && !RightUnordered) {
    bool LeftBelowRight;
    bool LeftAboveRight;
    // Numeric operands compare at guest x87 precision, retaining denormal
    // operand flags and the caller's masked or unmasked exception behavior.
    __asm__ volatile("fldt %[right]\n\tfldt %[left]\n\tfucomi %%st(1), %%st\n\t"
                     "setb %0\n\tseta %1\n\t"
                     "fstp %%st(0)\n\tfstp %%st(0)"
                     : "=q"(LeftBelowRight), "=q"(LeftAboveRight)
                     : [left] "m"(Left), [right] "m"(Right)
                     : "st", "st(1)", "cc");
    if (LeftBelowRight) {
      const auto& Selected = Maximum ? RightRaw : LeftRaw;
      return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
    }
    if (LeftAboveRight) {
      const auto& Selected = Maximum ? LeftRaw : RightRaw;
      return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
    }
    // glibc's x87 implementation retains the left operand for fminl ties
    // and the right operand for fmaxl ties, including opposite signed zeros.
    const auto& Tie = Maximum ? RightRaw : LeftRaw;
    return WithX87Sign(Tie, Tie.SignExponent & X87Sign);
  }

  // glibc quiets a signaling NaN, and chooses the payload when both operands
  // are NaNs, with x87 FADDP. It swaps when the right operand compares
  // unordered; preserve that operand order so payload/sign propagation and
  // invalid flags match the native implementation.
  long double Result;
  if (RightUnordered) {
    __asm__ volatile("fldt %1\n\tfldt %2\n\tfxch %%st(1)\n\tfaddp"
                     : "=t"(Result)
                     : "m"(Left), "m"(Right)
                     : "st(1)", "memory");
  } else {
    __asm__ volatile("fldt %1\n\tfldt %2\n\tfaddp"
                     : "=t"(Result)
                     : "m"(Left), "m"(Right)
                     : "st(1)", "memory");
  }
  return Result;
}

struct X87Comparison {
  bool Less;
  bool Greater;
};

X87Comparison CompareX87(const long double& Left, const long double& Right, bool Magnitude) noexcept {
  bool Less;
  bool Greater;
  if (Magnitude) {
    __asm__ volatile("fldt %[right]\n\tfabs\n\tfldt %[left]\n\tfabs\n\t"
                     "fucomi %%st(1), %%st\n\tsetb %0\n\tseta %1\n\t"
                     "fstp %%st(0)\n\tfstp %%st(0)"
                     : "=q"(Less), "=q"(Greater)
                     : [left] "m"(Left), [right] "m"(Right)
                     : "st", "st(1)", "cc");
  } else {
    __asm__ volatile("fldt %[right]\n\tfldt %[left]\n\tfucomi %%st(1), %%st\n\t"
                     "setb %0\n\tseta %1\n\tfstp %%st(0)\n\tfstp %%st(0)"
                     : "=q"(Less), "=q"(Greater)
                     : [left] "m"(Left), [right] "m"(Right)
                     : "st", "st(1)", "cc");
  }
  return {Less, Greater};
}

template<bool Maximum, bool PreferNumber, bool Magnitude>
long double X87C23FloatingExtremum(const long double& Left, const long double& Right) noexcept {
  const X87Encoding LeftRaw = ReadX87Encoding(Left);
  const X87Encoding RightRaw = ReadX87Encoding(Right);
  const bool LeftUnordered = X87OperandUnordered(LeftRaw);
  const bool RightUnordered = X87OperandUnordered(RightRaw);
  const X87Comparison Order = CompareX87(Left, Right, Magnitude);

  if (LeftUnordered || RightUnordered) {
    if constexpr (PreferNumber) {
      if (LeftUnordered != RightUnordered) {
        const long double& Number = LeftUnordered ? Right : Left;
        const X87Encoding& NumberRaw = LeftUnordered ? RightRaw : LeftRaw;
        CheckX87OperandForDomain(Number, NumberRaw);
        return WithX87Sign(NumberRaw, NumberRaw.SignExponent & X87Sign);
      }
    }

    long double Result;
    if (RightUnordered) {
      __asm__ volatile("fldt %1\n\tfldt %2\n\tfxch %%st(1)\n\tfaddp"
                       : "=t"(Result) : "m"(Left), "m"(Right) : "st(1)", "memory");
    } else {
      __asm__ volatile("fldt %1\n\tfldt %2\n\tfaddp"
                       : "=t"(Result) : "m"(Left), "m"(Right) : "st(1)", "memory");
    }
    return Result;
  }

  if (Order.Less) {
    const X87Encoding& Selected = Maximum ? RightRaw : LeftRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }
  if (Order.Greater) {
    const X87Encoding& Selected = Maximum ? LeftRaw : RightRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }

  if constexpr (Magnitude) {
    const X87Comparison NumericOrder = CompareX87(Left, Right, /*Magnitude=*/false);
    if (NumericOrder.Less) {
      const X87Encoding& Selected = Maximum ? RightRaw : LeftRaw;
      return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
    }
    if (NumericOrder.Greater) {
      const X87Encoding& Selected = Maximum ? LeftRaw : RightRaw;
      return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
    }
  }

  const bool LeftZero = (LeftRaw.SignExponent & X87Exponent) == 0 && LeftRaw.Significand == 0;
  const bool RightZero = (RightRaw.SignExponent & X87Exponent) == 0 && RightRaw.Significand == 0;
  if (LeftZero && RightZero &&
      (LeftRaw.SignExponent & X87Sign) != (RightRaw.SignExponent & X87Sign)) {
    const bool WantNegative = !Maximum;
    const X87Encoding& Selected = ((LeftRaw.SignExponent & X87Sign) != 0) == WantNegative ? LeftRaw : RightRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }
  return WithX87Sign(LeftRaw, LeftRaw.SignExponent & X87Sign);
}

template<bool Maximum>
long double X87LegacyMagnitudeExtremum(const long double& Left, const long double& Right) noexcept {
  const X87Encoding LeftRaw = ReadX87Encoding(Left);
  const X87Encoding RightRaw = ReadX87Encoding(Right);
  const bool LeftUnordered = X87OperandUnordered(LeftRaw);
  const bool RightUnordered = X87OperandUnordered(RightRaw);
  const bool LeftQuietNaN = X87IsQuietNaN(LeftRaw);
  const bool RightQuietNaN = X87IsQuietNaN(RightRaw);

  if (LeftQuietNaN && RightQuietNaN) {
    // Legacy fmaxmagl/fminmagl retain the left qNaN payload when both inputs
    // are quiet NaNs; C23 fmaximum_magl/fminimum_magl use a different path.
    return WithX87Sign(LeftRaw, LeftRaw.SignExponent & X87Sign);
  }
  if (LeftQuietNaN && !RightUnordered) {
    CheckX87OperandForDomain(Right, RightRaw);
    return WithX87Sign(RightRaw, RightRaw.SignExponent & X87Sign);
  }
  if (RightQuietNaN && !LeftUnordered) {
    // The legacy x87 path self-compares the right operand, so a subnormal in
    // the left position does not set DE when the right operand is a qNaN.
    return WithX87Sign(LeftRaw, LeftRaw.SignExponent & X87Sign);
  }
  if (LeftUnordered || RightUnordered) {
    // This preserves the legacy x87 FADDP NaN propagation and invalid flags
    // for signaling NaNs and unsupported encodings.
    return X87FloatingExtremum<Maximum>(Left, Right);
  }

  const X87Comparison MagnitudeOrder = CompareX87(Left, Right, /*Magnitude=*/true);
  if (MagnitudeOrder.Less) {
    const X87Encoding& Selected = Maximum ? RightRaw : LeftRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }
  if (MagnitudeOrder.Greater) {
    const X87Encoding& Selected = Maximum ? LeftRaw : RightRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }

  const X87Comparison NumericOrder = CompareX87(Left, Right, /*Magnitude=*/false);
  if (NumericOrder.Less) {
    const X87Encoding& Selected = Maximum ? RightRaw : LeftRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }
  if (NumericOrder.Greater) {
    const X87Encoding& Selected = Maximum ? LeftRaw : RightRaw;
    return WithX87Sign(Selected, Selected.SignExponent & X87Sign);
  }
  // Equal values (including signed zero and equivalent pseudo-denormals)
  // return the right argument in the legacy x87 implementation.
  return WithX87Sign(RightRaw, RightRaw.SignExponent & X87Sign);
}

long double ScaleX87(long double Value, long Exponent) noexcept {
  auto Input = ReadX87Encoding(Value);
  const uint16_t InputExponent = Input.SignExponent & X87Exponent;
  if (InputExponent == X87Exponent || (InputExponent == 0 && Input.Significand == 0) ||
      X87OperandUnordered(Input)) {
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value));
    return Value;
  }

  constexpr int ExtremeScale = 65536;
  const uint16_t Sign = Input.SignExponent & X87Sign;
  int Biased = InputExponent == 0 ? 1 : InputExponent;
  if (InputExponent == 0) {
    CheckX87OperandForDomain(Value, Input);
    const int Shift = std::countl_zero(Input.Significand);
    Input.Significand <<= Shift;
    Biased -= Shift;
  }
  Biased += Exponent > ExtremeScale ? ExtremeScale :
            Exponent < -ExtremeScale ? -ExtremeScale : static_cast<int>(Exponent);
  if (Biased > 0 && Biased < X87Exponent) {
    return WithX87Sign({Input.Significand, static_cast<uint16_t>(Biased)}, Sign);
  }

  // Form each operand inside the normal range, then let one x87
  // multiplication round the final result and record its exceptions.
  long double Left;
  long double Factor;
  if (Biased >= X87Exponent) {
    Left = WithX87Sign({X87IntegerBit, X87Exponent - 1}, Sign);
    Factor = 2.0L;
  } else if (Biased <= -64) {
    Left = WithX87Sign({X87IntegerBit, 1}, Sign);
    Factor = LDBL_MIN;
  } else {
    Left = WithX87Sign({Input.Significand, static_cast<uint16_t>(Biased + 64)}, Sign);
    Factor = 0x1p-64L;
  }
  long double Result;
  __asm__ volatile("fldt %1\n\tfldt %2\n\tfmulp" : "=t"(Result) : "m"(Left), "m"(Factor) : "st(1)");
  const auto Output = ReadX87Encoding(Result);
  const uint16_t OutputExponent = Output.SignExponent & X87Exponent;
  if ((OutputExponent == X87Exponent && Output.Significand == X87IntegerBit) ||
      (OutputExponent == 0 && Output.Significand == 0)) {
    errno = ERANGE;
  }
  return Result;
}

void CheckX87OperandForDomain(const long double& Value, X87Encoding Raw) noexcept {
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  const bool Denormal = Exponent == 0 && Raw.Significand != 0;
  const bool Unsupported = Exponent != 0 && (Raw.Significand & X87IntegerBit) == 0;
  const bool Signaling = Exponent == X87Exponent && Raw.Significand != X87IntegerBit &&
                         (Raw.Significand & X87QuietBit) == 0;
  if (Denormal || Unsupported || Signaling) {
    // A quiet domain comparison can record DE or IE before the arithmetic.
    __asm__ volatile("fldt %0\n\tfldz\n\tfucompp" : : "m"(Value) : "st", "st(1)");
  }
}

template<bool Nearest>
long double X87RemainderLoop(const long double& Left, const long double& Right, uint16_t& Status) noexcept {
  long double Result;
  // FSTSW is waiting. Keep its final condition codes for remquol before
  // FSTP drops the divisor and leaves the 80-bit result in ST(0).
  if constexpr (Nearest) {
    __asm__ volatile("fldt %3\n\tfldt %2\n1:\n\tfprem1\n\tfstsw %1\n\ttestw $0x0400, %1\n\tjnz 1b\n\tfstp %%st(1)"
                     : "=t"(Result), "=&a"(Status) : "m"(Left), "m"(Right) : "st(1)", "cc");
  } else {
    __asm__ volatile("fldt %3\n\tfldt %2\n1:\n\tfprem\n\tfstsw %1\n\ttestw $0x0400, %1\n\tjnz 1b\n\tfstp %%st(1)"
                     : "=t"(Result), "=&a"(Status) : "m"(Left), "m"(Right) : "st(1)", "cc");
  }
  return Result;
}

template<bool Nearest>
long double X87Remainder(const long double& Left, const long double& Right) noexcept {
  const auto LHS = ReadX87Encoding(Left);
  const auto RHS = ReadX87Encoding(Right);
  if constexpr (Nearest) {
    CheckX87OperandForDomain(Right, RHS);
    CheckX87OperandForDomain(Left, LHS);
  } else {
    CheckX87OperandForDomain(Left, LHS);
    CheckX87OperandForDomain(Right, RHS);
  }
  const bool LeftInfinite = (LHS.SignExponent & X87Exponent) == X87Exponent && LHS.Significand == X87IntegerBit;
  const bool RightZero = (RHS.SignExponent & X87Exponent) == 0 && RHS.Significand == 0;
  if ((LeftInfinite || RightZero) && !X87OperandUnordered(LHS) && !X87OperandUnordered(RHS)) {
    // The default glibc math mode handles these domain cases without doing
    // the invalid FPREM operation. Invalid is raised in SSE before EDOM.
    double Zero = 0;
    __asm__ volatile("divsd %0, %0" : "+x"(Zero));
    errno = EDOM;
    return WithX87Sign({X87IntegerBit | X87QuietBit, X87Exponent}, X87Sign);
  }

  uint16_t Status;
  return X87RemainderLoop<Nearest>(Left, Right, Status);
}

template<typename UInt>
UInt TotalOrderKey(UInt Bits) noexcept {
  // Reverse the encoding order for negatives and put positives after them.
  // The encoding already orders signaling, quiet and payload for positives.
  constexpr UInt Sign = UInt{1} << (sizeof(UInt) * 8 - 1);
  return (Bits & Sign) != 0 ? ~Bits : Bits ^ Sign;
}

template<typename UInt>
UInt MagnitudeOrderKey(UInt Bits) noexcept {
  // The positive encodings already follow IEEE magnitude order, including
  // signaling NaNs before quiet NaNs and ascending payloads in each class.
  constexpr UInt Sign = UInt{1} << (sizeof(UInt) * 8 - 1);
  return Bits & ~Sign;
}

unsigned NaNTagDigit(unsigned char Character) noexcept {
  if (Character >= '0' && Character <= '9') {
    return Character - '0';
  }
  const unsigned Lower = Character | ('a' ^ 'A');
  return Lower >= 'a' && Lower <= 'f' ? Lower - 'a' + 10 : 16;
}

uint64_t ParseNaNTag(const char* Tag) noexcept {
  // The guest glibc ABI rejects a tag containing any character outside its
  // ASCII letter/digit/underscore grammar before attempting conversion.
  for (const auto* Cursor = Tag; *Cursor; ++Cursor) {
    const unsigned Lower = static_cast<unsigned char>(*Cursor) | ('a' ^ 'A');
    if (!(*Cursor >= '0' && *Cursor <= '9') && !(Lower >= 'a' && Lower <= 'z') && *Cursor != '_') {
      return 0;
    }
  }

  unsigned Base = 10;
  if (Tag[0] == '0') {
    Base = 8;
    if (Tag[1] == 'x' || Tag[1] == 'X') {
      Base = 16;
      Tag += 2;
    }
  }
  const uint64_t Limit = UINT64_MAX / Base;
  const uint64_t LastDigit = UINT64_MAX % Base;
  uint64_t Mantissa = 0;
  bool Overflow = false;
  for (unsigned Digit = NaNTagDigit(*Tag); Digit < Base; Digit = NaNTagDigit(*++Tag)) {
    if (Mantissa > Limit || (Mantissa == Limit && Digit > LastDigit)) {
      Overflow = true;
      Mantissa = UINT64_MAX;
    } else {
      Mantissa = Mantissa * Base + Digit;
    }
  }
  if (Overflow) {
    // Match the overflow errno observable on the glibc 2.39 guest baseline.
    errno = ERANGE;
  }
  return *Tag == '\0' ? Mantissa : 0;
}

bool IsSignalingNaN(double Value) noexcept {
  const auto Bits = std::bit_cast<uint64_t>(Value) & 0x7fffffffffffffffULL;
  return Bits > 0x7ff0000000000000ULL && Bits < 0x7ff8000000000000ULL;
}

bool IsSignalingNaN(float Value) noexcept {
  const auto Bits = std::bit_cast<uint32_t>(Value) & 0x7fffffffU;
  return Bits > 0x7f800000U && Bits < 0x7fc00000U;
}

template<typename UInt, typename Float>
Float GetNaNPayload(const Float* Value) noexcept {
  constexpr UInt Infinity = std::bit_cast<UInt>(std::numeric_limits<Float>::infinity());
  constexpr UInt QuietBit = UInt{1} << (std::numeric_limits<Float>::digits - 2);
  constexpr UInt FractionMask = (QuietBit << 1) - 1;
  const UInt Bits = std::bit_cast<UInt>(*Value);
  if ((Bits & Infinity) != Infinity || (Bits & FractionMask) == 0) {
    return -1;
  }
  // The payload is an exactly representable integer in this format.
  return static_cast<Float>(static_cast<int64_t>(Bits & (QuietBit - 1)));
}

template<typename UInt, typename Float>
int SetNaNPayload(Float* Destination, Float Payload, bool Signaling) noexcept {
  constexpr unsigned FractionBits = std::numeric_limits<Float>::digits - 1;
  constexpr UInt ExponentBias = std::numeric_limits<Float>::max_exponent - 1;
  constexpr UInt ImplicitBit = UInt{1} << FractionBits;
  constexpr UInt Infinity = std::bit_cast<UInt>(std::numeric_limits<Float>::infinity());
  constexpr UInt QuietBit = ImplicitBit >> 1;
  const UInt Bits = std::bit_cast<UInt>(Payload);
  if (Bits == 0 && !Signaling) {
    *Destination = std::bit_cast<Float>(Infinity | QuietBit);
    return 0;
  }

  // Include the sign in this range check: the valid nonzero payloads are
  // positive integers up to QuietBit - 1. Decode without comparing NaNs or
  // converting fractional inputs so rejection leaves the FP environment alone.
  const UInt BiasedExponent = Bits >> FractionBits;
  if (BiasedExponent >= ExponentBias && BiasedExponent <= ExponentBias + FractionBits - 2) {
    const unsigned Shift = FractionBits - (BiasedExponent - ExponentBias);
    const UInt Significand = ImplicitBit | (Bits & (ImplicitBit - 1));
    if ((Significand & ((UInt{1} << Shift) - 1)) == 0) {
      *Destination = std::bit_cast<Float>(Infinity | (Signaling ? 0 : QuietBit) | (Significand >> Shift));
      return 0;
    }
  }
  *Destination = 0;
  return 1;
}

long double GetNaNPayloadl(const long double* Value) noexcept {
  const X87Encoding Raw = ReadX87Encoding(*Value);
  if ((Raw.SignExponent & X87Exponent) != X87Exponent ||
      (Raw.Significand & (X87IntegerBit - 1)) == 0) {
    return WithX87Sign({X87IntegerBit, 0x3fff}, X87Sign);
  }

  const uint64_t Payload = Raw.Significand & (X87QuietBit - 1);
  if (Payload == 0) {
    return WithX87Sign({0, 0}, 0);
  }
  const unsigned MostSignificantBit = 63 - std::countl_zero(Payload);
  return WithX87Sign({Payload << (63 - MostSignificantBit),
                      static_cast<uint16_t>(0x3fff + MostSignificantBit)}, 0);
}

int SetNaNPayloadl(long double* Destination, long double Payload, bool Signaling) noexcept {
  const X87Encoding Raw = ReadX87Encoding(Payload);
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  const bool Negative = (Raw.SignExponent & X87Sign) != 0;
  uint64_t PayloadBits = 0;
  bool Valid = !Negative;

  if (Valid && Exponent == 0 && Raw.Significand == 0) {
    Valid = !Signaling;
  } else if (Valid && Exponent >= 0x3fff && Exponent <= 0x403c &&
             (Raw.Significand & X87IntegerBit) != 0) {
    const unsigned Shift = 0x403e - Exponent;
    const uint64_t FractionMask = (uint64_t{1} << Shift) - 1;
    Valid = (Raw.Significand & FractionMask) == 0;
    if (Valid) {
      PayloadBits = Raw.Significand >> Shift;
      Valid = PayloadBits != 0 || !Signaling;
    }
  } else {
    Valid = false;
  }

  if (!Valid) {
    __builtin_memset(Destination, 0, sizeof(*Destination));
    return 1;
  }

  const X87Encoding Result {X87IntegerBit | (Signaling ? 0 : X87QuietBit) | PayloadBits,
                            X87Exponent};
  __builtin_memset(Destination, 0, sizeof(*Destination));
  __builtin_memcpy(Destination, &Result, sizeof(Result));
  return 0;
}

// Guest SSE arithmetic quiets signaling NaNs and records invalid in MXCSR.
double PropagateNaN(double Left, double Right) noexcept {
  __asm__ volatile("addsd %1, %0" : "+x"(Left) : "x"(Right));
  return Left;
}

float PropagateNaN(float Left, float Right) noexcept {
  __asm__ volatile("addss %1, %0" : "+x"(Left) : "x"(Right));
  return Left;
}

// Quiet comparisons raise invalid for signaling NaNs while returning false
// for unordered operands. Keep the comparison in the guest's FP environment.
bool HasInfiniteMagnitude(double Value) noexcept {
  const double Magnitude = std::bit_cast<double>(std::bit_cast<uint64_t>(Value) & 0x7fffffffffffffffULL);
  bool Infinite;
  __asm__ volatile("ucomisd %2, %1\n\tseta %0" : "=q"(Infinite) : "x"(Magnitude), "x"(DBL_MAX) : "cc");
  return Infinite;
}

bool HasInfiniteMagnitude(float Value) noexcept {
  const float Magnitude = std::bit_cast<float>(std::bit_cast<uint32_t>(Value) & 0x7fffffffU);
  bool Infinite;
  __asm__ volatile("ucomiss %2, %1\n\tseta %0" : "=q"(Infinite) : "x"(Magnitude), "x"(FLT_MAX) : "cc");
  return Infinite;
}

bool HasInfiniteMagnitude(long double Value) noexcept {
  const long double Maximum = std::numeric_limits<long double>::max();
  bool Infinite;
  __asm__ volatile("fldt %[value]\n\tfabs\n\tfldt %[maximum]\n\tfxch %%st(1)\n\t"
                   "fucomip %%st(1), %%st\n\tseta %[infinite]\n\tfstp %%st(0)"
                   : [infinite] "=q"(Infinite)
                   : [value] "m"(Value), [maximum] "m"(Maximum)
                   : "st", "st(1)", "cc");
  return Infinite;
}

template<typename UInt, typename Float>
Float StepToAdjacentValue(Float Value, bool Down) noexcept {
  constexpr UInt Sign = UInt{1} << (sizeof(UInt) * 8 - 1);
  constexpr UInt Infinity = std::bit_cast<UInt>(static_cast<Float>(__builtin_inf()));
  // Reflected encodings let both directions share the upward cases.
  const UInt Reflection = Down ? Sign : 0;
  const UInt DirectedBits = std::bit_cast<UInt>(Value) ^ Reflection;
  const UInt Magnitude = DirectedBits & ~Sign;
  if (Magnitude > Infinity) {
    return PropagateNaN(Value, Value);
  }
  if (Magnitude == 0) {
    return std::bit_cast<Float>(Reflection | UInt{1});
  }
  if ((DirectedBits & Sign) != 0) {
    return std::bit_cast<Float>((DirectedBits - UInt{1}) ^ Reflection);
  }

  // glibc's positive upward path performs a quiet guest comparison, making
  // the denormal-operand flag observable before stepping the original bits.
  if (HasInfiniteMagnitude(Value)) {
    return Value;
  }
  return std::bit_cast<Float>((DirectedBits + UInt{1}) ^ Reflection);
}

enum class FloatingOrder { Less, Equal, Greater, Unordered };

FloatingOrder DecodeFloatingOrder(bool Above, bool Below, bool Unordered) noexcept {
  if (Unordered) {
    return FloatingOrder::Unordered;
  }
  if (Above) {
    return FloatingOrder::Greater;
  }
  return Below ? FloatingOrder::Less : FloatingOrder::Equal;
}

FloatingOrder CompareQuietly(double Left, double Right) noexcept {
  bool Above, Below, Unordered;
  __asm__ volatile("ucomisd %4, %3\n\tseta %0\n\tsetb %1\n\tsetp %2"
                   : "=q"(Above), "=q"(Below), "=q"(Unordered) : "x"(Left), "x"(Right) : "cc");
  return DecodeFloatingOrder(Above, Below, Unordered);
}

FloatingOrder CompareQuietly(float Left, float Right) noexcept {
  bool Above, Below, Unordered;
  __asm__ volatile("ucomiss %4, %3\n\tseta %0\n\tsetb %1\n\tsetp %2"
                   : "=q"(Above), "=q"(Below), "=q"(Unordered) : "x"(Left), "x"(Right) : "cc");
  return DecodeFloatingOrder(Above, Below, Unordered);
}

FloatingOrder CompareNextToward(double From, const long double& Toward) noexcept {
  bool Above, Below, Unordered;
  __asm__ volatile("fldt %4\n\tfldl %3\n\tfucomip %%st(1), %%st\n\tfstp %%st(0)\n\tseta %0\n\tsetb %1\n\tsetp %2"
                   : "=q"(Above), "=q"(Below), "=q"(Unordered) : "m"(From), "m"(Toward) : "st", "st(1)", "cc");
  return DecodeFloatingOrder(Above, Below, Unordered);
}

FloatingOrder CompareNextToward(float From, const long double& Toward) noexcept {
  bool Above, Below, Unordered;
  __asm__ volatile("fldt %4\n\tflds %3\n\tfucomip %%st(1), %%st\n\tfstp %%st(0)\n\tseta %0\n\tsetb %1\n\tsetp %2"
                   : "=q"(Above), "=q"(Below), "=q"(Unordered) : "m"(From), "m"(Toward) : "st", "st(1)", "cc");
  return DecodeFloatingOrder(Above, Below, Unordered);
}

double PropagateNextTowardNaN(double From, const long double& Toward) noexcept {
  double Result;
  __asm__ volatile("fldl %1\n\tfldt %2\n\tfaddp\n\tfstpl %0" : "=m"(Result) : "m"(From), "m"(Toward) : "st", "st(1)");
  return Result;
}

float PropagateNextTowardNaN(float From, const long double& Toward) noexcept {
  float Result;
  __asm__ volatile("fldt %2\n\tfadds %1\n\tfstps %0" : "=m"(Result) : "m"(From), "m"(Toward) : "st");
  return Result;
}

void RaiseNextTowardRangeFlags(double Value, bool Overflow) noexcept {
  if (Overflow) {
    __asm__ volatile("addsd %0, %0" : "+x"(Value));
  } else {
    __asm__ volatile("mulsd %0, %0" : "+x"(Value));
  }
}

void RaiseNextTowardRangeFlags(float Value, bool Overflow) noexcept {
  if (Overflow) {
    __asm__ volatile("addss %0, %0" : "+x"(Value));
  } else {
    __asm__ volatile("mulss %0, %0" : "+x"(Value));
  }
}

template<typename UInt, typename Float>
Float NextToward(Float From, const long double& Toward) noexcept {
  constexpr UInt SignBit = UInt{1} << (sizeof(UInt) * 8 - 1);
  constexpr UInt Infinity = std::bit_cast<UInt>(std::numeric_limits<Float>::infinity());
  const UInt FromBits = std::bit_cast<UInt>(From);
  const UInt FromMagnitude = FromBits & ~SignBit;
  const auto Target = ReadX87Encoding(Toward);
  const UInt TargetSign = (Target.SignExponent & X87Sign) != 0 ? SignBit : 0;
  if (FromMagnitude > Infinity || ((Target.SignExponent & X87Exponent) == X87Exponent &&
                                   (Target.Significand & ~X87IntegerBit) != 0)) {
    return PropagateNextTowardNaN(From, Toward);
  }

  // Comparing at the original x87 precision also observes its input flags.
  // A cast of Toward to Float could round it to From and erase the direction.
  const auto Order = CompareNextToward(From, Toward);
  if (Order == FloatingOrder::Equal) {
    return FromMagnitude == 0 ? std::bit_cast<Float>(TargetSign) : From;
  }
  if (FromMagnitude == 0) {
    const Float Smallest = std::bit_cast<Float>(TargetSign | UInt{1});
    RaiseNextTowardRangeFlags(Smallest, false);
    return Smallest;
  }

  const bool FromNegative = (FromBits & SignBit) != 0;
  // Noncanonical x87 inputs may compare unordered outside the NaN path.
  // On that path glibc steps away from zero.
  const bool Decrement = Order != FloatingOrder::Unordered && FromNegative != (Order == FloatingOrder::Greater);
  const UInt Step = Decrement ? FromBits - 1 : FromBits + 1;
  const UInt Exponent = Step & Infinity;
  if (Exponent == 0 || Exponent == Infinity) {
    // Match the x86 exception source and MXCSR behavior without changing
    // the representable neighbor under FTZ, DAZ or a directed rounding mode.
    RaiseNextTowardRangeFlags(From, Exponent == Infinity);
    errno = ERANGE;
  }
  return std::bit_cast<Float>(Step);
}

template<typename UInt, typename Float>
Float SelectFloatingExtremum(Float Left, Float Right, bool Maximum, bool PreferNumber, bool Magnitude = false) noexcept {
  constexpr UInt SignBit = UInt{1} << (sizeof(UInt) * 8 - 1);
  constexpr UInt Infinity = std::bit_cast<UInt>(static_cast<Float>(__builtin_inf()));
  constexpr UInt QuietBit = UInt{1} << (std::numeric_limits<Float>::digits - 2);
  const UInt LeftBits = std::bit_cast<UInt>(Left);
  const UInt RightBits = std::bit_cast<UInt>(Right);
  // Compare sign-cleared values in the guest so DAZ and denormal exceptions
  // still apply. Select from the original operands, including on a tie.
  const Float CompareLeft = Magnitude ? std::bit_cast<Float>(LeftBits & ~SignBit) : Left;
  const Float CompareRight = Magnitude ? std::bit_cast<Float>(RightBits & ~SignBit) : Right;
  switch (CompareQuietly(CompareLeft, CompareRight)) {
  case FloatingOrder::Less:
    return Maximum ? Right : Left;
  case FloatingOrder::Greater:
    return Maximum ? Left : Right;
  case FloatingOrder::Equal:
    // The guest comparison can also see subnormals as signed zero under
    // DAZ. Pick the original operand so its payload remains intact.
    if (((LeftBits ^ RightBits) & SignBit) == 0) {
      return Left;
    }
    return ((LeftBits & SignBit) == 0) == Maximum ? Left : Right;
  case FloatingOrder::Unordered:
    if (PreferNumber) {
      // A quiet self-comparison of the numeric operand also observes its
      // denormal-operand exception independently of the other operand.
      if (CompareQuietly(Right, Right) != FloatingOrder::Unordered) {
        return Right;
      }
      if (CompareQuietly(Left, Left) != FloatingOrder::Unordered) {
        return Left;
      }
    }
    // The initial UCOMI has already handled invalid for either signaling
    // operand. Preserve glibc's preference for the left NaN when both qualify.
    const UInt NaNBits = (LeftBits & ~SignBit) > Infinity ? LeftBits : RightBits;
    return std::bit_cast<Float>(NaNBits | QuietBit);
  }
  __builtin_unreachable();
}

template<typename UInt, typename Float>
Float SelectLegacyMagnitudeExtremum(Float Left, Float Right, bool Maximum) noexcept {
  constexpr UInt SignBit = UInt{1} << (sizeof(UInt) * 8 - 1);
  const UInt LeftBits = std::bit_cast<UInt>(Left);
  const UInt RightBits = std::bit_cast<UInt>(Right);
  if (IsSignalingNaN(Left) || IsSignalingNaN(Right)) {
    return PropagateNaN(Left, Right);
  }

  const Float LeftMagnitude = std::bit_cast<Float>(LeftBits & ~SignBit);
  const Float RightMagnitude = std::bit_cast<Float>(RightBits & ~SignBit);
  switch (CompareQuietly(LeftMagnitude, RightMagnitude)) {
  case FloatingOrder::Less:
    return Maximum ? Right : Left;
  case FloatingOrder::Greater:
    return Maximum ? Left : Right;
  case FloatingOrder::Equal:
    // The legacy routines use MAXSS/MAXSD or MINSS/MINSD for equal
    // magnitudes. These instructions choose the right operand on ties,
    // including opposite signed zeros and DAZ-equal subnormals.
    if constexpr (sizeof(Float) == sizeof(double)) {
      if (Maximum) {
        __asm__ volatile("maxsd %1, %0" : "+x"(Left) : "x"(Right));
      } else {
        __asm__ volatile("minsd %1, %0" : "+x"(Left) : "x"(Right));
      }
    } else {
      if (Maximum) {
        __asm__ volatile("maxss %1, %0" : "+x"(Left) : "x"(Right));
      } else {
        __asm__ volatile("minss %1, %0" : "+x"(Left) : "x"(Right));
      }
    }
    return Left;
  case FloatingOrder::Unordered: {
    // glibc self-compares the right operand to choose a number when it is
    // numeric. If it is unordered, it keeps the left operand. Besides
    // selecting the same qNaN payload, this preserves its asymmetric DE
    // behavior for a subnormal paired with a qNaN.
    return CompareQuietly(Right, Right) == FloatingOrder::Unordered ? Left : Right;
  }
  }
  __builtin_unreachable();
}

template<typename UInt, typename Float, typename Numeric>
Float BesselJ(int Order, Float Value, Numeric Evaluate) noexcept {
  constexpr UInt Infinity = std::bit_cast<UInt>(std::numeric_limits<Float>::infinity());
  constexpr UInt SignBit = UInt{1} << (sizeof(UInt) * 8 - 1);
  const UInt Bits = std::bit_cast<UInt>(Value);
  const UInt Magnitude = MagnitudeOrderKey(Bits);
  if (Magnitude > Infinity) {
    return PropagateNaN(Value, Value);
  }
  if (Magnitude == 0 || Magnitude == Infinity) {
    if (Order == 0 && Magnitude == 0) {
      return 1;
    }
    // musl j1 returns +0 for either infinity. Retain the guest sign
    // from both J(n, -x) and J(-n, x) for odd orders, without negating n.
    const bool Negative = (Order & 1) && ((Order < 0) != ((Bits & SignBit) != 0));
    return std::bit_cast<Float>(Negative ? SignBit : UInt{0});
  }
  return Evaluate(Value);
}

double BesselDivideByZero(double Numerator) noexcept {
  __asm__ volatile("divsd %1, %0" : "+x"(Numerator) : "x"(0.0));
  return Numerator;
}

float BesselDivideByZero(float Numerator) noexcept {
  __asm__ volatile("divss %1, %0" : "+x"(Numerator) : "x"(0.0f));
  return Numerator;
}

template<typename UInt, typename Float, typename Numeric>
Float BesselY(Float Value, Numeric Evaluate, bool PositivePole = false) noexcept {
  constexpr UInt QuietBit = UInt{1} << (std::numeric_limits<Float>::digits - 2);
  switch (CompareQuietly(Value, Float{0})) {
  case FloatingOrder::Greater:
    return Evaluate(Value);
  case FloatingOrder::Unordered:
    // The comparison already reported any signaling-NaN exception.
    return std::bit_cast<Float>(std::bit_cast<UInt>(Value) | QuietBit);
  case FloatingOrder::Less:
    BesselDivideByZero(Float{0});
    errno = EDOM;
    return std::numeric_limits<Float>::quiet_NaN();
  case FloatingOrder::Equal: {
    const Float Result = BesselDivideByZero(PositivePole ? Float{1} : Float{-1});
    errno = ERANGE;
    return Result;
  }
  }
  __builtin_unreachable();
}

int FinishSignalingComparison(bool RightAtLeastLeft, bool LeftAtLeastRight) noexcept {
  // Both comparisons report below on unordered operands. A trapping COMI
  // exits before this point, so errno is written only after a masked invalid.
  if (!RightAtLeastLeft && !LeftAtLeastRight) {
    errno = EDOM;
  }
  return RightAtLeastLeft && LeftAtLeastRight;
}

enum class X87IntegralRounding : uint8_t {
  TowardZero,
  Downward,
  Upward,
};

long double RoundX87Integral(long double Value, X87IntegralRounding Rounding) noexcept {
  auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;

  // Let x87 preserve/quiet NaNs and raise invalid for signaling NaNs and
  // unsupported encodings. This leaves infinity and quiet NaNs unchanged.
  if (Exponent == X87Exponent || (Exponent != 0 && (Raw.Significand & X87IntegerBit) == 0)) {
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value) : : "memory");
    return Value;
  }

  if (Exponent == 0 && Raw.Significand == 0) {
    return Value;
  }

  const int UnbiasedExponent = static_cast<int>(Exponent) - 0x3fff;
  if (UnbiasedExponent < 0) {
    const bool RoundAwayFromZero = (Rounding == X87IntegralRounding::Downward && Sign != 0) ||
                                   (Rounding == X87IntegralRounding::Upward && Sign == 0);
    const X87Encoding Result = RoundAwayFromZero ? X87Encoding {X87IntegerBit, 0x3fff} : X87Encoding {0, 0};
    return WithX87Sign(Result, Sign);
  }

  if (UnbiasedExponent >= 63) {
    return Value;
  }

  const uint64_t Unit = uint64_t {1} << (63 - UnbiasedExponent);
  const uint64_t Fraction = Raw.Significand & (Unit - 1);
  if (Fraction == 0) {
    return Value;
  }

  Raw.Significand -= Fraction;
  const bool RoundAwayFromZero = (Rounding == X87IntegralRounding::Downward && Sign != 0) ||
                                 (Rounding == X87IntegralRounding::Upward && Sign == 0);
  if (RoundAwayFromZero) {
    Raw.Significand += Unit;
    if (Raw.Significand == 0) {
      Raw.Significand = X87IntegerBit;
      Raw.SignExponent = static_cast<uint16_t>((Raw.SignExponent & X87Sign) | (Exponent + 1));
    }
  }
  return WithX87Sign(Raw, Sign);
}

int64_t X87FistpToI64(const long double& Value) noexcept {
  int64_t Result;
  __asm__ volatile("fldt %1\n\tfistpq %0" : "=m"(Result) : "m"(Value) : "st", "memory");
  return Result;
}

void RaiseSSEInvalid() noexcept {
  double Zero = 0.0;
  __asm__ volatile("divsd %0, %0" : "+x"(Zero) : : "memory");
}

int64_t RoundUnnormalX87ToI64(X87Encoding Raw, int UnbiasedExponent) noexcept {
  const bool Negative = (Raw.SignExponent & X87Sign) != 0;
  uint64_t Magnitude = 0;
  if (UnbiasedExponent == -1) {
    // The native x86-64 lroundl implementation assumes normalized inputs in
    // this binade and rounds every value with exponent -1 away from zero.
    Magnitude = 1;
  } else if (UnbiasedExponent >= 0) {
    const unsigned Shift = 63 - UnbiasedExponent;
    const uint64_t Unit = uint64_t {1} << Shift;
    Magnitude = Raw.Significand >> Shift;
    const uint64_t Fraction = Raw.Significand & (Unit - 1);
    if (Fraction >= (Unit >> 1)) {
      ++Magnitude;
    }
  }

  const uint64_t Bits = Negative ? uint64_t {0} - Magnitude : Magnitude;
  return std::bit_cast<int64_t>(Bits);
}

long double RoundX87AwayFromZero(long double Value) noexcept {
  constexpr int Bias = 0x3fff;
  auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  if (Exponent == X87Exponent) {
    // Preserve infinities and quiet NaNs; x87 arithmetic quiets signaling
    // NaNs and unsupported special encodings while recording invalid.
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value) : : "memory");
    return Value;
  }

  const int Unbiased = Exponent - Bias;
  if (Unbiased < 0) {
    const bool RoundToOne = Unbiased == -1 && Raw.Significand >= X87IntegerBit;
    Raw = RoundToOne ? X87Encoding {X87IntegerBit, Bias} : X87Encoding {0, 0};
  } else if (Unbiased < 63) {
    // Round the significand directly so finite values do not depend on x87
    // rounding control or set PE. Round exact midpoints away from zero.
    const uint64_t Unit = uint64_t{1} << (63 - Unbiased);
    const uint64_t Fraction = Raw.Significand & (Unit - 1);
    const uint64_t Half = Unit >> 1;
    Raw.Significand -= Fraction;
    if (Fraction >= Half) {
      Raw.Significand += Unit;
      if (Raw.Significand == 0) {
        ++Raw.SignExponent;
        Raw.Significand = X87IntegerBit;
      }
    }
  }
  return WithX87Sign(Raw, Sign);
}

int64_t RoundX87ToI64(long double Value) noexcept {
  const X87Encoding Raw = ReadX87Encoding(Value);
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  const int UnbiasedExponent = static_cast<int>(Exponent) - 0x3fff;

  if (Exponent != 0 && Exponent != X87Exponent && (Raw.Significand & X87IntegerBit) == 0) {
    if (UnbiasedExponent <= 62) {
      return RoundUnnormalX87ToI64(Raw, UnbiasedExponent);
    }
    // For larger exponents native glibc falls back to x87 conversion. FISTP
    // reports invalid for these unsupported encodings without changing RC.
    return X87FistpToI64(Value);
  }

  if (Exponent == X87Exponent) {
    // FISTP handles infinities, NaNs, and unsupported special encodings. In
    // particular, FISTP records x87 invalid for signaling NaNs; delivery of
    // an unmasked x87 exception may be deferred until a later waiting op.
    return X87FistpToI64(Value);
  }

  const long double Rounded = RoundX87AwayFromZero(Value);
  const X87Encoding RoundedRaw = ReadX87Encoding(Rounded);
  if (UnbiasedExponent == 62 && (Raw.SignExponent & X87Sign) == 0 &&
      (RoundedRaw.SignExponent & X87Exponent) == 0x403e) {
    // Native glibc's software-rounded positive limit overflow raises invalid
    // in SSE, unlike FISTP's x87 invalid path for values already out of range.
    RaiseSSEInvalid();
    return std::numeric_limits<int64_t>::min();
  }
  return X87FistpToI64(Rounded);
}
}

extern "C" {
__attribute__((visibility("default"))) int __signgam = 0;

long double fabsl(long double Value) noexcept {
  return WithX87Sign(ReadX87Encoding(Value), 0);
}

long double copysignl(long double Value, long double Sign) noexcept {
  return WithX87Sign(ReadX87Encoding(Value), ReadX87Encoding(Sign).SignExponent & X87Sign);
}

long double ldexpl(long double Value, int Exponent) noexcept {
  return ScaleX87(Value, Exponent);
}

long double scalbnl(long double Value, int Exponent) noexcept {
  return ScaleX87(Value, Exponent);
}

long double scalblnl(long double Value, long Exponent) noexcept {
  return ScaleX87(Value, Exponent);
}

long double ceill(long double Value) noexcept {
  return RoundX87Integral(Value, X87IntegralRounding::Upward);
}

long double modfl(long double Value, long double* Integral) noexcept {
  const auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  const int UnbiasedExponent = Exponent - 0x3fff;
  if (UnbiasedExponent < 0) {
    if (Integral != nullptr) {
      *Integral = WithX87Sign({0, 0}, Sign);
    }
    return Value;
  }

  const bool Unsupported = (Raw.Significand & X87IntegerBit) == 0;
  if (UnbiasedExponent >= 63) {
    if (Exponent == X87Exponent || (UnbiasedExponent > 63 && Unsupported)) {
      // Quiet signaling NaNs and handle unsupported encodings in guest x87.
      __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value) : : "memory");
    }
    if (Integral != nullptr) {
      *Integral = Value;
    }
    if (Exponent == X87Exponent && (Raw.Significand & ~X87IntegerBit) != 0) {
      return Value;
    }
    return WithX87Sign({0, 0}, Sign);
  }

  const uint64_t FractionMask = (uint64_t{1} << (63 - UnbiasedExponent)) - 1;
  const uint64_t Fraction = Raw.Significand & FractionMask;
  if (Integral != nullptr) {
    *Integral = WithX87Sign({Raw.Significand & ~FractionMask, Exponent}, Sign);
  }
  if (Fraction == 0) {
    return WithX87Sign({0, 0}, Sign);
  }
  if (Unsupported) {
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value) : : "memory");
    return Value;
  }

  // Normalize the remaining bits exactly, independent of x87 precision and rounding.
  const int Shift = std::countl_zero(Fraction);
  return WithX87Sign({Fraction << Shift, static_cast<uint16_t>(Exponent - Shift)}, Sign);
}

long double frexpl(long double Value, int* Exponent) noexcept {
  constexpr int Bias = 0x3fff;
  auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  const uint16_t InputExponent = Raw.SignExponent & X87Exponent;
  if (InputExponent == X87Exponent || (InputExponent == 0 && Raw.Significand == 0)) {
    if (Exponent != nullptr) {
      *Exponent = 0;
    }
    // Preserve the x87 signed zero and infinity; quiet an sNaN in x87.
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value) : : "memory");
    return Value;
  }

  int ScaleExponent = 0;
  if (InputExponent == 0) {
    // Normalize true and pseudo-denormals with an exact power-of-two scale.
    // Guest x87 observes DE and glibc's behavior under a lower precision control.
    constexpr float Scale = 0x1p65f;
    long double Normalized;
    __asm__ volatile("fldt %1\n\tfmuls %2\n\tfstpt %0" : "=m"(Normalized) : "m"(Value), "m"(Scale) : "st", "memory");
    Raw = ReadX87Encoding(Normalized);
    ScaleExponent = 65;
  }
  if (Exponent != nullptr) {
    *Exponent = (Raw.SignExponent & X87Exponent) - Bias + 1 - ScaleExponent;
  }
  return WithX87Sign({Raw.Significand, Bias - 1}, Sign);
}

int ilogbl(long double Value) noexcept {
  const auto Raw = ReadX87Encoding(Value);
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  constexpr int Lowest = std::numeric_limits<int>::min();
  constexpr int Highest = std::numeric_limits<int>::max();

  int Result;
  if (Exponent == 0 && Raw.Significand == 0) {
    Result = Lowest;
  } else if (Exponent == X87Exponent && Raw.Significand == X87IntegerBit) {
    Result = Highest;
  } else {
    // An invalid x87 conversion of a NaN produces INT_MIN. Wait before
    // setting errno so an unmasked x87 exception is delivered first.
    __asm__ volatile("fldt %1\n\tfxtract\n\tfstp %%st(0)\n\tfistpl %0\n\tfwait"
                     : "=m"(Result) : "m"(Value) : "st", "st(1)");
  }
  if (Result == Lowest || Result == Highest) {
    errno = EDOM;
    double Zero = 0;
    __asm__ volatile("divsd %0, %0" : "+x"(Zero) : : "memory");
  }
  return Result;
}

long double logbl(long double Value) noexcept {
  long double Result;
  // FXTRACT leaves the exact exponent beneath the significand in guest x87.
  __asm__ volatile("fldt %1\n\tfxtract\n\tfstp %%st(0)"
                   : "=t"(Result) : "m"(Value) : "st(1)");
  return Result;
}

long double sqrtl(long double Value) noexcept {
  const auto Raw = ReadX87Encoding(Value);
  CheckX87OperandForDomain(Value, Raw);
  if ((Raw.SignExponent & X87Sign) != 0 && Raw.Significand != 0 && !X87OperandUnordered(Raw)) {
    // glibc's default domain path raises SSE invalid before setting errno.
    double Zero = 0;
    __asm__ volatile("divsd %0, %0" : "+x"(Zero));
    errno = EDOM;
    return WithX87Sign({X87IntegerBit | X87QuietBit, X87Exponent}, X87Sign);
  }
  __asm__ volatile("fsqrt" : "+t"(Value));
  return Value;
}

long double fmodl(long double Left, long double Right) noexcept {
  return X87Remainder<false>(Left, Right);
}

long double remainderl(long double Left, long double Right) noexcept {
  return X87Remainder<true>(Left, Right);
}

long double remquol(long double Left, long double Right, int* Quotient) noexcept {
  const auto LHS = ReadX87Encoding(Left);
  const auto RHS = ReadX87Encoding(Right);
  const uint16_t LeftExponent = LHS.SignExponent & X87Exponent;
  const uint16_t RightExponent = RHS.SignExponent & X87Exponent;
  if (LeftExponent == X87Exponent || (RightExponent == 0 && RHS.Significand == 0) ||
      X87OperandUnordered(LHS) || X87OperandUnordered(RHS)) {
    // glibc performs (x*y)/(x*y) on invalid input, preserving the
    // caller's quotient storage and errno, including for NaN operands.
    long double Result;
    __asm__ volatile("fldt %1\n\tfldt %2\n\tfmulp\n\tfdiv %%st(0), %%st" : "=t"(Result) : "m"(Left), "m"(Right) : "st(1)");
    return Result;
  }
  if (RightExponent == X87Exponent) {
    CheckX87OperandForDomain(Left, LHS);
    if (Quotient != nullptr) {
      *Quotient = 0;
    }
    return WithX87Sign(LHS, LHS.SignExponent & X87Sign);
  }

  uint16_t Status;
  const long double Result = X87RemainderLoop<true>(Left, Right, Status);
  // C0:C3:C1 holds the magnitude of the completed quotient modulo eight.
  const int Magnitude = ((Status >> 6) & 4) | ((Status >> 13) & 2) | ((Status >> 9) & 1);
  if (Quotient != nullptr) {
    *Quotient = ((LHS.SignExponent ^ RHS.SignExponent) & X87Sign) != 0 ? -Magnitude : Magnitude;
  }
  return Result;
}

double nexttoward(double From, long double Toward) noexcept {
  return NextToward<uint64_t>(From, Toward);
}

float nexttowardf(float From, long double Toward) noexcept {
  return NextToward<uint32_t>(From, Toward);
}

int __fpclassifyl(long double Value) noexcept {
  const X87Encoding Raw = ReadX87Encoding(Value);
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  if (Exponent == 0 && (Raw.Significand & X87IntegerBit) == 0) {
    return Raw.Significand == 0 ? FP_ZERO : FP_SUBNORMAL;
  }
  if ((Raw.Significand & X87IntegerBit) == 0) {
    return FP_NAN; // Unsupported unnormal or pseudo-special encoding.
  }
  if (Exponent == X87Exponent) {
    return Raw.Significand == X87IntegerBit ? FP_INFINITE : FP_NAN;
  }
  return FP_NORMAL; // An explicit integer bit includes pseudo-denormals.
}

int __finitel(long double Value) noexcept {
  return (ReadX87Encoding(Value).SignExponent & X87Exponent) != X87Exponent;
}

int finitel(long double Value) noexcept {
  return (ReadX87Encoding(Value).SignExponent & X87Exponent) != X87Exponent;
}

int __signbitl(long double Value) noexcept {
  // glibc exposes the sign as the x87 status-word C1 mask.
  return (ReadX87Encoding(Value).SignExponent & X87Sign) != 0 ? 0x0200 : 0;
}

int __issignalingl(long double Value) noexcept {
  const X87Encoding Raw = ReadX87Encoding(Value);
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  if (Exponent != 0 && (Raw.Significand & X87IntegerBit) == 0) {
    return 1;
  }
  return Exponent == X87Exponent && (Raw.Significand & X87QuietBit) == 0 &&
         Raw.Significand != X87IntegerBit;
}

double j0(double Value) noexcept {
  return BesselJ<uint64_t>(0, Value, FEXWasmJ0Bridge);
}

float j0f(float Value) noexcept {
  return BesselJ<uint32_t>(0, Value, FEXWasmJ0fBridge);
}

double j1(double Value) noexcept {
  return BesselJ<uint64_t>(1, Value, FEXWasmJ1Bridge);
}

float j1f(float Value) noexcept {
  return BesselJ<uint32_t>(1, Value, FEXWasmJ1fBridge);
}

double jn(int Order, double Value) noexcept {
  return BesselJ<uint64_t>(Order, Value, [Order](double x) { return FEXWasmJnBridge(Order, x); });
}

float jnf(int Order, float Value) noexcept {
  return BesselJ<uint32_t>(Order, Value, [Order](float x) { return FEXWasmJnfBridge(Order, x); });
}

double y0(double Value) noexcept {
  return BesselY<uint64_t>(Value, FEXWasmY0Bridge);
}

float y0f(float Value) noexcept {
  return BesselY<uint32_t>(Value, FEXWasmY0fBridge);
}

double y1(double Value) noexcept {
  return BesselY<uint64_t>(Value, FEXWasmY1Bridge);
}

float y1f(float Value) noexcept {
  return BesselY<uint32_t>(Value, FEXWasmY1fBridge);
}

double yn(int Order, double Value) noexcept {
  return BesselY<uint64_t>(Value, [Order](double x) { return FEXWasmYnBridge(Order, x); }, Order < 0 && (Order & 1));
}

float ynf(int Order, float Value) noexcept {
  return BesselY<uint32_t>(Value, [Order](float x) { return FEXWasmYnfBridge(Order, x); }, Order < 0 && (Order & 1));
}
extern __attribute__((weak, alias("__signgam"), visibility("default"))) int signgam;

double lgamma(double value) noexcept {
  return fexfn_pack_lgamma_r(value, &signgam);
}

float lgammaf(float value) noexcept {
  return fexfn_pack_lgammaf_r(value, &signgam);
}

// GNU complex values are decoded under the x86-64 guest ABI. The host thunk
// receives only the already-supported scalar arguments.
double cabs(__complex__ double Value) noexcept {
  const double Real = __real__ Value;
  const double Imaginary = __imag__ Value;
  if (IsSignalingNaN(Real) || IsSignalingNaN(Imaginary)) {
    return PropagateNaN(Real, Imaginary);
  }
  return fexfn_pack_hypot(Real, Imaginary);
}

float cabsf(__complex__ float Value) noexcept {
  const float Real = __real__ Value;
  const float Imaginary = __imag__ Value;
  if (IsSignalingNaN(Real) || IsSignalingNaN(Imaginary)) {
    return PropagateNaN(Real, Imaginary);
  }
  return fexfn_pack_hypotf(Real, Imaginary);
}

double carg(__complex__ double Value) noexcept {
  const double Real = __real__ Value;
  const double Imaginary = __imag__ Value;
  if (IsSignalingNaN(Real) || IsSignalingNaN(Imaginary)) {
    return PropagateNaN(Real, Imaginary);
  }
  return fexfn_pack_atan2(Imaginary, Real);
}

float cargf(__complex__ float Value) noexcept {
  const float Real = __real__ Value;
  const float Imaginary = __imag__ Value;
  if (IsSignalingNaN(Real) || IsSignalingNaN(Imaginary)) {
    return PropagateNaN(Real, Imaginary);
  }
  return fexfn_pack_atan2f(Imaginary, Real);
}

__complex__ double cproj(__complex__ double Value) noexcept {
  // The first infinite component ends classification, including FP side effects.
  if (HasInfiniteMagnitude(__real__ Value) || HasInfiniteMagnitude(__imag__ Value)) {
    __real__ Value = __builtin_inf();
    __imag__ Value = std::bit_cast<double>(std::bit_cast<uint64_t>(__imag__ Value) & 0x8000000000000000ULL);
  }
  return Value;
}

__complex__ float cprojf(__complex__ float Value) noexcept {
  if (HasInfiniteMagnitude(__real__ Value) || HasInfiniteMagnitude(__imag__ Value)) {
    __real__ Value = __builtin_inff();
    __imag__ Value = std::bit_cast<float>(std::bit_cast<uint32_t>(__imag__ Value) & 0x80000000U);
  }
  return Value;
}

__complex__ long double cprojl(__complex__ long double Value) noexcept {
  if (HasInfiniteMagnitude(__real__ Value) || HasInfiniteMagnitude(__imag__ Value)) {
    uint16_t Status;
    __asm__ volatile("fldt %1\n\tfxam\n\tfnstsw %0\n\tfstp %%st(0)"
                     : "=am"(Status) : "m"(__imag__ Value) : "st");
    const X87Encoding Real {X87IntegerBit, X87Exponent};
    const X87Encoding Imaginary {0, static_cast<uint16_t>((Status & 0x0200) != 0 ? X87Sign : 0)};
    auto* Components = reinterpret_cast<unsigned char*>(&Value);
    __builtin_memcpy(Components, &Real, sizeof(Real));
    __builtin_memcpy(Components + sizeof(long double), &Imaginary, sizeof(Imaginary));
  }
  return Value;
}

double creal(__complex__ double Value) noexcept {
  return __real__ Value;
}

float crealf(__complex__ float Value) noexcept {
  return __real__ Value;
}

double cimag(__complex__ double Value) noexcept {
  return __imag__ Value;
}

float cimagf(__complex__ float Value) noexcept {
  return __imag__ Value;
}

long double creall(__complex__ long double Value) noexcept {
  return __real__ Value;
}

long double cimagl(__complex__ long double Value) noexcept {
  return __imag__ Value;
}

__complex__ double conj(__complex__ double Value) noexcept {
  const auto Imaginary = std::bit_cast<uint64_t>(__imag__ Value);
  __imag__ Value = std::bit_cast<double>(Imaginary ^ 0x8000000000000000ULL);
  return Value;
}

__complex__ float conjf(__complex__ float Value) noexcept {
  const auto Imaginary = std::bit_cast<uint32_t>(__imag__ Value);
  __imag__ Value = std::bit_cast<float>(Imaginary ^ 0x80000000U);
  return Value;
}

__complex__ long double conjl(__complex__ long double Value) noexcept {
  const X87Encoding Imaginary = ReadX87Encoding(__imag__ Value);
  const uint16_t Sign = (Imaginary.SignExponent & X87Sign) ^ X87Sign;
  __imag__ Value = WithX87Sign(Imaginary, Sign);
  return Value;
}

double nan(const char* Tag) noexcept {
  const uint64_t Payload = ParseNaNTag(Tag) & 0x0007ffffffffffffULL;
  return std::bit_cast<double>(0x7ff8000000000000ULL | Payload);
}

float nanf(const char* Tag) noexcept {
  const uint32_t Payload = static_cast<uint32_t>(ParseNaNTag(Tag)) & 0x003fffffU;
  return std::bit_cast<float>(0x7fc00000U | Payload);
}

long double nanl(const char* Tag) noexcept {
  const uint64_t Payload = ParseNaNTag(Tag) & (X87IntegerBit - 1);
  return WithX87Sign({X87IntegerBit | X87QuietBit | Payload, X87Exponent}, 0);
}

double nextup(double Value) noexcept {
  return StepToAdjacentValue<uint64_t>(Value, false);
}

float nextupf(float Value) noexcept {
  return StepToAdjacentValue<uint32_t>(Value, false);
}

double nextdown(double Value) noexcept {
  return StepToAdjacentValue<uint64_t>(Value, true);
}

float nextdownf(float Value) noexcept {
  return StepToAdjacentValue<uint32_t>(Value, true);
}

long double nextupl(long double Value) noexcept {
  return StepX87Adjacent(Value, false);
}

long double nextdownl(long double Value) noexcept {
  return StepX87Adjacent(Value, true);
}

double roundeven(double Value) noexcept {
  // Immediate 8 selects nearest-even independently of MXCSR and suppresses
  // the precision exception, while leaving signaling NaN invalid enabled.
  __asm__ volatile("roundsd $8, %0, %0" : "+x"(Value));
  return Value;
}

float roundevenf(float Value) noexcept {
  __asm__ volatile("roundss $8, %0, %0" : "+x"(Value));
  return Value;
}

long double rintl(long double Value) noexcept {
  // FRNDINT uses the guest x87 rounding mode, sets PE for inexact results,
  // and leaves the control word and existing sticky flags intact.
  __asm__ volatile("frndint" : "+t"(Value));
  return Value;
}

long double floorl(long double Value) noexcept {
  return RoundX87Integral(Value, X87IntegralRounding::Downward);
}

long double roundl(long double Value) noexcept {
  return RoundX87AwayFromZero(Value);
}

long lroundl(long double Value) noexcept {
  return static_cast<long>(RoundX87ToI64(Value));
}

long long llroundl(long double Value) noexcept {
  return static_cast<long long>(RoundX87ToI64(Value));
}

long lrintl(long double Value) noexcept {
  long Result;
  // FISTP rounds the original binary80 value using the guest x87 RC and
  // reports invalid/inexact through the x87 status word.
  __asm__ volatile("fldt %1\n\tfistpq %0" : "=m"(Result) : "m"(Value) : "st", "memory");
  return Result;
}

long long llrintl(long double Value) noexcept {
  long long Result;
  __asm__ volatile("fldt %1\n\tfistpq %0" : "=m"(Result) : "m"(Value) : "st", "memory");
  return Result;
}

long double roundevenl(long double Value) noexcept {
  constexpr int Bias = 0x3fff;
  auto Raw = ReadX87Encoding(Value);
  const uint16_t Sign = Raw.SignExponent & X87Sign;
  const uint16_t Exponent = Raw.SignExponent & X87Exponent;
  if (Exponent == X87Exponent) {
    // Let guest x87 arithmetic quiet signaling NaNs and record invalid.
    __asm__ volatile("fadd %%st(0), %%st" : "+t"(Value));
    return Value;
  }

  const int Unbiased = Exponent - Bias;
  if (Unbiased < 0) {
    const bool RoundToOne = Unbiased == -1 && Raw.Significand > X87IntegerBit;
    Raw = RoundToOne ? X87Encoding {X87IntegerBit, Bias} : X87Encoding {0, 0};
  } else if (Unbiased < 63) {
    // Alter the encoded significand so finite rounding cannot raise inexact
    // or depend on the guest x87 rounding or precision control.
    const uint64_t Unit = uint64_t{1} << (63 - Unbiased);
    const uint64_t Fraction = Raw.Significand & (Unit - 1);
    const uint64_t Half = Unit >> 1;
    Raw.Significand -= Fraction;
    if (Fraction > Half || (Fraction == Half && (Raw.Significand & Unit) != 0)) {
      Raw.Significand += Unit;
      if (Raw.Significand == 0) {
        ++Raw.SignExponent;
        Raw.Significand = X87IntegerBit;
      }
    }
  }
  return WithX87Sign(Raw, Sign);
}

long double truncl(long double Value) noexcept {
  return RoundX87Integral(Value, X87IntegralRounding::TowardZero);
}

double fmaximum(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/false);
}

long double fmaxl(long double Left, long double Right) noexcept {
  return X87FloatingExtremum<true>(Left, Right);
}

float fmaximumf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/false);
}

long double fmaximuml(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<true, false, false>(Left, Right);
}

double fminimum(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/false);
}

long double fminl(long double Left, long double Right) noexcept {
  return X87FloatingExtremum<false>(Left, Right);
}

long double fdiml(long double Left, long double Right) noexcept {
  bool LeftAboveRight;
  bool Unordered;
  __asm__ volatile("fldt %[right]\n\tfldt %[left]\n\tfucomi %%st(1), %%st\n\tseta %0\n\tsetp %1\n\tfstp %%st(0)\n\tfstp %%st(0)"
                   : "=q"(LeftAboveRight), "=q"(Unordered)
                   : [left] "m"(Left), [right] "m"(Right)
                   : "st", "st(1)", "cc");

  if (!LeftAboveRight && !Unordered) {
    long double Zero;
    __asm__ volatile("fldz" : "=t"(Zero));
    return Zero;
  }

  long double Result;
  __asm__ volatile("fldt %[right]\n\tfldt %[left]\n\tfsub %%st(1), %%st(0)\n\tfstpt %[result]\n\tfstp %%st(0)"
                   : [result] "=m"(Result)
                   : [left] "m"(Left), [right] "m"(Right)
                   : "st", "st(1)", "memory");

  const X87Encoding LeftRaw = ReadX87Encoding(Left);
  const X87Encoding RightRaw = ReadX87Encoding(Right);
  const X87Encoding ResultRaw = ReadX87Encoding(Result);
  const bool FiniteInputs = (LeftRaw.SignExponent & X87Exponent) != X87Exponent &&
                            (RightRaw.SignExponent & X87Exponent) != X87Exponent;
  const bool InfiniteResult = (ResultRaw.SignExponent & X87Exponent) == X87Exponent &&
                              ResultRaw.Significand == X87IntegerBit;
  if (FiniteInputs && InfiniteResult) {
    errno = ERANGE;
  }
  return Result;
}

float fminimumf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/false);
}

long double fminimuml(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<false, false, false>(Left, Right);
}

double fmaximum_num(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/true);
}

float fmaximum_numf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/true);
}

long double fmaximum_numl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<true, true, false>(Left, Right);
}

double fminimum_num(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/true);
}

float fminimum_numf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/true);
}

long double fminimum_numl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<false, true, false>(Left, Right);
}

double fmaxmag(double Left, double Right) noexcept {
  return SelectLegacyMagnitudeExtremum<uint64_t>(Left, Right, /*Maximum=*/true);
}

float fmaxmagf(float Left, float Right) noexcept {
  return SelectLegacyMagnitudeExtremum<uint32_t>(Left, Right, /*Maximum=*/true);
}

long double fmaxmagl(long double Left, long double Right) noexcept {
  return X87LegacyMagnitudeExtremum<true>(Left, Right);
}

double fminmag(double Left, double Right) noexcept {
  return SelectLegacyMagnitudeExtremum<uint64_t>(Left, Right, /*Maximum=*/false);
}

float fminmagf(float Left, float Right) noexcept {
  return SelectLegacyMagnitudeExtremum<uint32_t>(Left, Right, /*Maximum=*/false);
}

long double fminmagl(long double Left, long double Right) noexcept {
  return X87LegacyMagnitudeExtremum<false>(Left, Right);
}

double fmaximum_mag(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/false, /*Magnitude=*/true);
}

float fmaximum_magf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/false, /*Magnitude=*/true);
}

long double fmaximum_magl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<true, false, true>(Left, Right);
}

double fminimum_mag(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/false, /*Magnitude=*/true);
}

float fminimum_magf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/false, /*Magnitude=*/true);
}

long double fminimum_magl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<false, false, true>(Left, Right);
}

double fmaximum_mag_num(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/true, /*Magnitude=*/true);
}

float fmaximum_mag_numf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/true, /*PreferNumber=*/true, /*Magnitude=*/true);
}

long double fmaximum_mag_numl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<true, true, true>(Left, Right);
}

double fminimum_mag_num(double Left, double Right) noexcept {
  return SelectFloatingExtremum<uint64_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/true, /*Magnitude=*/true);
}

float fminimum_mag_numf(float Left, float Right) noexcept {
  return SelectFloatingExtremum<uint32_t>(Left, Right, /*Maximum=*/false, /*PreferNumber=*/true, /*Magnitude=*/true);
}

long double fminimum_mag_numl(long double Left, long double Right) noexcept {
  return X87C23FloatingExtremum<false, true, true>(Left, Right);
}

int __issignaling(double Value) noexcept {
  return IsSignalingNaN(Value);
}

int __issignalingf(float Value) noexcept {
  return IsSignalingNaN(Value);
}

int __iseqsig(double Left, double Right) noexcept {
  bool RightAtLeastLeft, LeftAtLeastRight;
  __asm__ volatile("comisd %2, %3\n\tsetae %0\n\tcomisd %3, %2\n\tsetae %1"
                   : "=q"(RightAtLeastLeft), "=q"(LeftAtLeastRight) : "x"(Left), "x"(Right) : "cc");
  return FinishSignalingComparison(RightAtLeastLeft, LeftAtLeastRight);
}

int __iseqsigf(float Left, float Right) noexcept {
  bool RightAtLeastLeft, LeftAtLeastRight;
  __asm__ volatile("comiss %2, %3\n\tsetae %0\n\tcomiss %3, %2\n\tsetae %1"
                   : "=q"(RightAtLeastLeft), "=q"(LeftAtLeastRight) : "x"(Left), "x"(Right) : "cc");
  return FinishSignalingComparison(RightAtLeastLeft, LeftAtLeastRight);
}

int __iseqsigl(long double Left, long double Right) noexcept {
  bool RightAtLeastLeft, LeftAtLeastRight;
  // FCOMI signals for quiet and signaling NaNs, as required by this comparison.
  __asm__ volatile("fldt %[left]\n\tfldt %[right]\n\tfcomi %%st(1), %%st\n\t"
                   "fxch %%st(1)\n\tsetae %0\n\tfcomip %%st(1), %%st\n\t"
                   "fstp %%st(0)\n\tsetae %1"
                   : "=q"(RightAtLeastLeft), "=q"(LeftAtLeastRight)
                   : [left] "m"(Left), [right] "m"(Right)
                   : "st", "st(1)", "cc");
  return FinishSignalingComparison(RightAtLeastLeft, LeftAtLeastRight);
}

int canonicalize(double* Destination, const double* Source) noexcept {
  const double Value = *Source;
  *Destination = IsSignalingNaN(Value) ? PropagateNaN(Value, Value) : Value;
  return 0;
}

int canonicalizef(float* Destination, const float* Source) noexcept {
  const float Value = *Source;
  *Destination = IsSignalingNaN(Value) ? PropagateNaN(Value, Value) : Value;
  return 0;
}

int __iscanonicall(long double Value) noexcept {
  return X87IsCanonical(ReadX87Encoding(Value));
}

int canonicalizel(long double* Destination, const long double* Source) noexcept {
  const X87Encoding Raw = ReadX87Encoding(*Source);
  if (!X87IsCanonical(Raw)) {
    return 1;
  }

  if (X87IsSignalingNaN(Raw)) {
    X87Encoding Quieted;
    // Let x87 quiet the NaN, preserving its payload and setting its invalid flag.
    __asm__ volatile("fldt %1\n\tfadd %%st(0), %%st(0)\n\tfstpt %0"
                     : "=m"(Quieted) : "m"(*Source) : "st");
    __builtin_memcpy(Destination, &Quieted, sizeof(Quieted));
  } else {
    __builtin_memcpy(Destination, &Raw, sizeof(Raw));
  }
  return 0;
}

double getpayload(const double* Value) noexcept {
  return GetNaNPayload<uint64_t>(Value);
}

float getpayloadf(const float* Value) noexcept {
  return GetNaNPayload<uint32_t>(Value);
}

long double getpayloadl(const long double* Value) noexcept {
  return GetNaNPayloadl(Value);
}

int setpayload(double* Destination, double Payload) noexcept {
  return SetNaNPayload<uint64_t>(Destination, Payload, /*Signaling=*/false);
}

int setpayloadf(float* Destination, float Payload) noexcept {
  return SetNaNPayload<uint32_t>(Destination, Payload, /*Signaling=*/false);
}

int setpayloadl(long double* Destination, long double Payload) noexcept {
  return SetNaNPayloadl(Destination, Payload, /*Signaling=*/false);
}

int setpayloadsig(double* Destination, double Payload) noexcept {
  return SetNaNPayload<uint64_t>(Destination, Payload, /*Signaling=*/true);
}

int setpayloadsigf(float* Destination, float Payload) noexcept {
  return SetNaNPayload<uint32_t>(Destination, Payload, /*Signaling=*/true);
}

int setpayloadsigl(long double* Destination, long double Payload) noexcept {
  return SetNaNPayloadl(Destination, Payload, /*Signaling=*/true);
}

int FEXLibMTotalOrderByPointer(const double* Left, const double* Right) noexcept {
  return TotalOrderKey(std::bit_cast<uint64_t>(*Left)) <= TotalOrderKey(std::bit_cast<uint64_t>(*Right));
}

int FEXLibMTotalOrderfByPointer(const float* Left, const float* Right) noexcept {
  return TotalOrderKey(std::bit_cast<uint32_t>(*Left)) <= TotalOrderKey(std::bit_cast<uint32_t>(*Right));
}

int FEXLibMTotalOrderlByPointer(const long double* Left, const long double* Right) noexcept {
  return X87BeforeOrEqual(ReadX87Encoding(*Left), ReadX87Encoding(*Right));
}

int FEXLibMTotalOrderByValue(double Left, double Right) noexcept {
  return TotalOrderKey(std::bit_cast<uint64_t>(Left)) <= TotalOrderKey(std::bit_cast<uint64_t>(Right));
}

int FEXLibMTotalOrderfByValue(float Left, float Right) noexcept {
  return TotalOrderKey(std::bit_cast<uint32_t>(Left)) <= TotalOrderKey(std::bit_cast<uint32_t>(Right));
}

int FEXLibMTotalOrderlByValue(long double Left, long double Right) noexcept {
  return X87BeforeOrEqual(ReadX87Encoding(Left), ReadX87Encoding(Right));
}

int FEXLibMTotalOrderMagByPointer(const double* Left, const double* Right) noexcept {
  return MagnitudeOrderKey(std::bit_cast<uint64_t>(*Left)) <= MagnitudeOrderKey(std::bit_cast<uint64_t>(*Right));
}

int FEXLibMTotalOrderMagfByPointer(const float* Left, const float* Right) noexcept {
  return MagnitudeOrderKey(std::bit_cast<uint32_t>(*Left)) <= MagnitudeOrderKey(std::bit_cast<uint32_t>(*Right));
}

int FEXLibMTotalOrderMaglByPointer(const long double* Left, const long double* Right) noexcept {
  return X87MagnitudeBeforeOrEqual(ReadX87Encoding(*Left), ReadX87Encoding(*Right));
}

int FEXLibMTotalOrderMagByValue(double Left, double Right) noexcept {
  return MagnitudeOrderKey(std::bit_cast<uint64_t>(Left)) <= MagnitudeOrderKey(std::bit_cast<uint64_t>(Right));
}

int FEXLibMTotalOrderMagfByValue(float Left, float Right) noexcept {
  return MagnitudeOrderKey(std::bit_cast<uint32_t>(Left)) <= MagnitudeOrderKey(std::bit_cast<uint32_t>(Right));
}

int FEXLibMTotalOrderMaglByValue(long double Left, long double Right) noexcept {
  return X87MagnitudeBeforeOrEqual(ReadX87Encoding(Left), ReadX87Encoding(Right));
}
}

// glibc 2.31 changed these interfaces from values to pointers. The old
// symbol versions must continue to accept the original ABI.
__asm__(".symver FEXLibMTotalOrderByValue,totalorder@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderfByValue,totalorderf@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderlByValue,totalorderl@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderByPointer,totalorder@@GLIBC_2.31");
__asm__(".symver FEXLibMTotalOrderfByPointer,totalorderf@@GLIBC_2.31");
__asm__(".symver FEXLibMTotalOrderlByPointer,totalorderl@@GLIBC_2.31");
__asm__(".symver FEXLibMTotalOrderMagByValue,totalordermag@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderMagfByValue,totalordermagf@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderMaglByValue,totalordermagl@GLIBC_2.25");
__asm__(".symver FEXLibMTotalOrderMagByPointer,totalordermag@@GLIBC_2.31");
__asm__(".symver FEXLibMTotalOrderMagfByPointer,totalordermagf@@GLIBC_2.31");
__asm__(".symver FEXLibMTotalOrderMaglByPointer,totalordermagl@@GLIBC_2.31");

// glibc keeps compatibility versions for symbols whose default ABI was
// updated after GLIBC_2.2.5. The guest wrappers currently share the same
// implementation across those symbol versions.
#define FEX_LIBM_COMPAT_VERSION(name, default_version) \
  __asm__(".symver " #name "," #name "@GLIBC_2.2.5"); \
  __asm__(".symver " #name "," #name "@@" #default_version)
FEX_LIBM_COMPAT_VERSION(exp, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(expf, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(exp10, GLIBC_2.39);
FEX_LIBM_COMPAT_VERSION(exp10f, GLIBC_2.32);
// Historical GNU aliases share the exp10 implementations but have only the
// GLIBC_2.2.5 non-default symbol version.
__asm__(".symver exp10,pow10@GLIBC_2.2.5");
__asm__(".symver exp10f,pow10f@GLIBC_2.2.5");
FEX_LIBM_COMPAT_VERSION(exp2, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(exp2f, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(fmod, GLIBC_2.38);
FEX_LIBM_COMPAT_VERSION(fmodf, GLIBC_2.38);
FEX_LIBM_COMPAT_VERSION(hypot, GLIBC_2.35);
FEX_LIBM_COMPAT_VERSION(hypotf, GLIBC_2.35);
FEX_LIBM_COMPAT_VERSION(lgamma, GLIBC_2.23);
FEX_LIBM_COMPAT_VERSION(lgammaf, GLIBC_2.23);
FEX_LIBM_COMPAT_VERSION(log, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(logf, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(log2, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(log2f, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(pow, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(powf, GLIBC_2.27);
#undef FEX_LIBM_COMPAT_VERSION

LOAD_LIB(libm)
