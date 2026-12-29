// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SSEFloat.h"

#include "Interface/Core/Helpers/SSEFloatCommon.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU {
namespace {
  constexpr uint32_t MXCSRDE = 1U << 1;
  constexpr uint32_t MXCSROE = 1U << 3;
  constexpr uint32_t MXCSRDAZ = 1U << 6;
  constexpr uint32_t MXCSROverflowMask = 1U << 10;
  constexpr uint32_t MXCSRUnderflowMask = 1U << 11;
  constexpr uint32_t MXCSRFTZ = 1U << 15;
  constexpr uint32_t MXCSRUE = 1U << 4;
  constexpr uint32_t MXCSRPE = 1U << 5;
  constexpr uint32_t F32Sign = 0x80000000U;
  constexpr uint32_t F32Exponent = 0x7f800000U;
  constexpr uint32_t F32Fraction = 0x007fffffU;
  constexpr uint32_t F32QuietNaN = 0x00400000U;
  constexpr uint64_t F128SignMask = UINT64_C(0x8000000000000000);
  constexpr uint64_t F128F32MinimumNormalHigh = UINT64_C(0x3f81000000000000);

  bool IsSubnormal(uint32_t Bits) {
    return (Bits & F32Exponent) == 0 && (Bits & F32Fraction) != 0;
  }

  bool IsNaN(uint32_t Bits) {
    return (Bits & F32Exponent) == F32Exponent && (Bits & F32Fraction) != 0;
  }

  bool IsSignalingNaN(uint32_t Bits) {
    return IsNaN(Bits) && (Bits & F32QuietNaN) == 0;
  }

  uint32_t ApplyUnmaskedExceptionPriority(uint32_t MXCSR, uint32_t Flags) {
    // Only unmasked IE/DE/ZE discard lower-priority flags.
    // Unmasked OE/UE preserve exact/inexact PE (matching Intel x86-64 SSE).
    constexpr uint32_t StatusFlags[] = {1U << 0, 1U << 1, 1U << 2};
    for (uint32_t Index = 0; Index < 3; ++Index) {
      if ((Flags & StatusFlags[Index]) != 0 && (MXCSR & (1U << (Index + 7))) == 0) {
        const uint32_t LowerPriorityFlags = 0x3fU & ~((1U << (Index + 1)) - 1);
        return Flags & ~LowerPriorityFlags;
      }
    }
    return Flags;
  }

  bool IsExactF32Significand(float128_t Value) {
    // All finite f32 overflow/underflow intermediates are normal in f128
    // (48 high fraction bits in v[1], 64 low bits in v[0]). Exact in 24-bit
    // significand iff the lower 25 bits of v[1] and all of v[0] are zero.
    return Value.v[0] == 0 && (Value.v[1] & UINT64_C(0x0000000001ffffff)) == 0;
  }

  uint32_t ApplyDAZ(uint32_t Bits, bool DAZ) {
    return DAZ && IsSubnormal(Bits) ? Bits & F32Sign : Bits;
  }

  float128_t ToF128(softfloat_state& State, uint32_t Bits) {
    return f32_to_f128(&State, float32_t {Bits});
  }

  bool IsZero(float128_t Value) {
    return (Value.v[1] & ~F128SignMask) == 0 && Value.v[0] == 0;
  }

  bool IsNonzeroTinyF32Value(float128_t Value) {
    const uint64_t MagnitudeHigh = Value.v[1] & ~F128SignMask;
    const bool Nonzero = MagnitudeHigh != 0 || Value.v[0] != 0;
    return Nonzero && MagnitudeHigh < F128F32MinimumNormalHigh;
  }

  void FixExactZeroSign(float128_t& Value, uint32_t Operation, uint32_t LeftBits, uint32_t RightBits, uint8_t RoundingMode) {
    if (Operation != static_cast<uint32_t>(WasmSSEOperation::Add) && Operation != static_cast<uint32_t>(WasmSSEOperation::Subtract)) {
      return;
    }
    if (!IsZero(Value)) {
      return;
    }

    const bool LeftZero = (LeftBits & ~F32Sign) == 0;
    const bool RightZero = (RightBits & ~F32Sign) == 0;
    const bool LeftNegative = (LeftBits & F32Sign) != 0;
    const bool EffectiveRightNegative = ((RightBits & F32Sign) != 0) ^ (Operation == static_cast<uint32_t>(WasmSSEOperation::Subtract));

    // Same-sign zero inputs preserve that sign. Every other exact cancellation
    // is -0 only under round-toward-negative-infinity.
    const bool Negative = LeftZero && RightZero && LeftNegative == EffectiveRightNegative ? LeftNegative : RoundingMode == softfloat_round_min;
    Value.v[1] = Negative ? (uint64_t {1} << 63) : 0;
  }

  WasmSSEResult MakeResult(uint64_t ResultBits, uint32_t NewFlags) {
    return std::bit_cast<WasmSSEResult>(std::array<uint64_t, 2> {ResultBits, NewFlags});
  }

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Invalid Wasm SSE f32 operation {}", Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult WafexSSEFloat32(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                  uint64_t LeftBits, uint64_t RightBits) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("WafexSSEFloat32 called without a CPU state frame");
  }

  const uint32_t MXCSR = Frame->State.mxcsr;
  const bool DAZ = (MXCSR & MXCSRDAZ) != 0;
  const uint32_t OriginalLeft = static_cast<uint32_t>(LeftBits);
  const uint32_t OriginalRight = static_cast<uint32_t>(RightBits);
  const bool Unary = Operation == static_cast<uint32_t>(WasmSSEOperation::SquareRoot);
  if (Operation > static_cast<uint32_t>(WasmSSEOperation::SquareRoot)) {
    UnknownOperation(Operation);
  }

  const uint32_t Left = ApplyDAZ(OriginalLeft, DAZ);
  const uint32_t Right = Unary ? OriginalRight : ApplyDAZ(OriginalRight, DAZ);
  uint32_t NewFlags = 0;

  // SSE scalar arithmetic selects the first NaN operand, quiets an sNaN in
  // place, and raises IE if either operand is signaling.
  const bool LeftNaN = IsNaN(Left);
  const bool RightNaN = !Unary && IsNaN(Right);
  if (LeftNaN || RightNaN) {
    const uint32_t SelectedNaN = LeftNaN ? Left : Right;
    if (IsSignalingNaN(Left) || (!Unary && IsSignalingNaN(Right))) {
      NewFlags |= 1;
    }
    NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(static_cast<uint64_t>(SelectedNaN | F32QuietNaN), NewFlags);
  }

  // Unlike conversions, SSE arithmetic reports a denormal-operand exception
  // when DAZ is clear. A NaN operand suppresses this check above, and DIV by
  // zero or SQRT of a negative nonzero value take ZE/IE precedence without DE.
  const bool SkipDenormalOperand =
    (Operation == static_cast<uint32_t>(WasmSSEOperation::Divide) && (Right & ~F32Sign) == 0) ||
    (Operation == static_cast<uint32_t>(WasmSSEOperation::SquareRoot) && (Left & F32Sign) != 0 && (Left & ~F32Sign) != 0);
  if (!SkipDenormalOperand && !DAZ && (IsSubnormal(OriginalLeft) || (!Unary && IsSubnormal(OriginalRight)))) {
    NewFlags |= MXCSRDE;
  }

  softfloat_state State {};
  State.detectTininess = softfloat_tininess_beforeRounding;
  State.roundingMode = softfloat_round_odd;
  State.roundingPrecision = 80;

  float128_t Left128 = ToF128(State, Left);
  float128_t Right128 {};
  if (!Unary) {
    Right128 = ToF128(State, Right);
  }

  float128_t Intermediate = SSEFloatDetail::Intermediate(State, static_cast<WasmSSEOperation>(Operation), Left128, Right128);
  const softfloat_state FinalState = SSEFloatDetail::FinalRoundingState(MXCSR);
  FixExactZeroSign(Intermediate, Operation, Left, Right, FinalState.roundingMode);
  State.roundingMode = FinalState.roundingMode;
  const uint32_t ResultBits = static_cast<uint32_t>(f128_to_f32(&State, Intermediate).v);
  const bool TinyBeforeRounding = IsNonzeroTinyF32Value(Intermediate);
  NewFlags |= SSEFloatDetail::MXCSRFlags(State.exceptionFlags);

  uint32_t FinalBits = ResultBits;
  const bool UnderflowDetected = (NewFlags & MXCSRUE) != 0 || TinyBeforeRounding;
  if ((MXCSR & MXCSRUnderflowMask) == 0 && UnderflowDetected) {
    // With UE unmasked, x86 raises the underflow fault before committing the
    // result and preserves exact/inexact PE against the 24-bit unbounded-
    // exponent intermediate. Leave the candidate unflushed.
    NewFlags |= MXCSRUE;
  } else if ((MXCSR & MXCSRFTZ) != 0 && TinyBeforeRounding) {
    // FTZ tests tininess before f32 rounding (matching SSEFloat64.cpp). A value
    // just below FLT_MIN can round up to FLT_MIN normally yet still flush to
    // signed zero with UE|PE.
    FinalBits &= F32Sign;
    NewFlags |= MXCSRUE | MXCSRPE;
  }

  // On unmasked OE/UE, x86-64 rounds the intermediate to 24-bit precision with
  // unbounded exponent; clear PE on exact overflow/underflow and keep it on
  // inexact overflow/underflow.
  const bool UnmaskedOverflow = (NewFlags & MXCSROE) != 0 && (MXCSR & MXCSROverflowMask) == 0;
  const bool UnmaskedUnderflow = (NewFlags & MXCSRUE) != 0 && (MXCSR & MXCSRUnderflowMask) == 0;
  if (UnmaskedOverflow || UnmaskedUnderflow) {
    if (IsExactF32Significand(Intermediate)) {
      NewFlags &= ~MXCSRPE;
    } else {
      NewFlags |= MXCSRPE;
    }
  }

  NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(FinalBits, NewFlags);
}
} // namespace FEXCore::CPU
