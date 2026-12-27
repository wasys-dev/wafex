// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SSEFloat.h"

#include "SSEFloatCommon.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU {
namespace {
  constexpr uint64_t SignMask = UINT64_C(0x8000000000000000);
  constexpr uint64_t ExponentMask = UINT64_C(0x7ff0000000000000);
  constexpr uint64_t FractionMask = UINT64_C(0x000fffffffffffff);
  constexpr uint64_t QuietNaNMask = UINT64_C(0x0008000000000000);
  constexpr uint64_t F128SignMask = UINT64_C(0x8000000000000000);
  constexpr uint64_t F128F64MinimumNormalHigh = UINT64_C(0x3c01000000000000);
  constexpr uint32_t MXCSRInvalid = 1u << 0;
  constexpr uint32_t MXCSRDenormal = 1u << 1;
  constexpr uint32_t MXCSRDivideByZero = 1u << 2;
  constexpr uint32_t MXCSROverflow = 1u << 3;
  constexpr uint32_t MXCSRUnderflow = 1u << 4;
  constexpr uint32_t MXCSRPrecision = 1u << 5;
  constexpr uint32_t MXCSRDAZ = 1u << 6;
  constexpr uint32_t MXCSROverflowMask = 1u << 10;
  constexpr uint32_t MXCSRUnderflowMask = 1u << 11;
  constexpr uint32_t MXCSRFTZ = 1u << 15;

  bool IsSubnormal(uint64_t Bits) {
    return (Bits & ExponentMask) == 0 && (Bits & FractionMask) != 0;
  }

  bool IsNaN(uint64_t Bits) {
    return (Bits & ExponentMask) == ExponentMask && (Bits & FractionMask) != 0;
  }

  bool IsSignalingNaN(uint64_t Bits) {
    return IsNaN(Bits) && (Bits & QuietNaNMask) == 0;
  }

  bool IsNonzeroTinyF64Value(float128_t Value) {
    const uint64_t MagnitudeHigh = Value.v[1] & ~F128SignMask;
    const bool Nonzero = MagnitudeHigh != 0 || Value.v[0] != 0;
    return Nonzero && MagnitudeHigh < F128F64MinimumNormalHigh;
  }

  uint64_t ApplyDAZ(uint64_t Bits, uint32_t MXCSR) {
    if ((MXCSR & MXCSRDAZ) && IsSubnormal(Bits)) {
      return Bits & SignMask;
    }
    return Bits;
  }

  uint32_t ApplyUnmaskedExceptionPriority(uint32_t MXCSR, uint32_t Flags) {
    // Only unmasked IE/DE/ZE discard lower-priority flags.
    // Unmasked OE/UE preserve exact/inexact PE (matching Intel x86-64 SSE2).
    constexpr uint32_t StatusFlags[] = {MXCSRInvalid, MXCSRDenormal, MXCSRDivideByZero};
    for (uint32_t Index = 0; Index < 3; ++Index) {
      if ((Flags & StatusFlags[Index]) != 0 && (MXCSR & (1u << (Index + 7))) == 0) {
        const uint32_t LowerPriorityFlags = 0x3fu & ~((1u << (Index + 1)) - 1);
        return Flags & ~LowerPriorityFlags;
      }
    }
    return Flags;
  }

  bool IsExactF64Significand(float128_t Value) {
    // All finite f64 overflow/underflow intermediates are normal in f128.
    // f64 keeps all 48 fraction bits of v[1] plus the top 4 bits of v[0].
    return (Value.v[0] & UINT64_C(0x0fffffffffffffff)) == 0;
  }

  float128_t ToF128(softfloat_state& State, uint64_t Bits) {
    const float64_t F64 {.v = Bits};
    const extFloat80_t Extended = f64_to_extF80(&State, F64);
    return extF80_to_f128(&State, Extended);
  }

  bool IsFinite(uint64_t Bits) {
    return (Bits & ExponentMask) != ExponentMask;
  }

  bool IsExactZeroCancellation(WasmSSEOperation Operation, uint64_t LeftBits, uint64_t RightBits) {
    if (Operation != WasmSSEOperation::Add && Operation != WasmSSEOperation::Subtract) {
      return false;
    }

    if (Operation == WasmSSEOperation::Subtract) {
      RightBits ^= SignMask;
    }

    return IsFinite(LeftBits) && IsFinite(RightBits) && ((LeftBits ^ RightBits) & SignMask) != 0 &&
           (LeftBits & ~SignMask) == (RightBits & ~SignMask);
  }

  WasmSSEResult MakeResult(uint64_t ResultBits, uint32_t NewFlags) {
    return std::bit_cast<WasmSSEResult>(std::array<uint64_t, 2> {ResultBits, NewFlags});
  }

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm SSE f64 operation {}", Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult WafexSSEFloat64(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                  uint64_t LeftBits, uint64_t RightBits) {
  if (!Frame) {
    ERROR_AND_DIE_FMT("WafexSSEFloat64 called without a CPU state frame");
  }
  if (Operation > static_cast<uint32_t>(WasmSSEOperation::SquareRoot)) {
    UnknownOperation(Operation);
  }

  const auto SSEOperation = static_cast<WasmSSEOperation>(Operation);
  const uint32_t MXCSR = Frame->State.mxcsr;
  uint32_t ExtraFlags = 0;
  const bool UsesRightOperand = SSEOperation != WasmSSEOperation::SquareRoot;

  // SSE scalar arithmetic selects the first NaN operand, quiets it in place,
  // and raises IE if either consumed operand is signaling. This also happens
  // before denormal-operand handling: a NaN paired with a subnormal raises no
  // DE on the target x86 hardware.
  const bool LeftNaN = IsNaN(LeftBits);
  const bool RightNaN = UsesRightOperand && IsNaN(RightBits);
  if (LeftNaN || RightNaN) {
    const uint64_t SelectedNaN = (LeftNaN ? LeftBits : RightBits) | QuietNaNMask;
    if (IsSignalingNaN(LeftBits) || (UsesRightOperand && IsSignalingNaN(RightBits))) {
      ExtraFlags |= MXCSRInvalid;
    }
    Frame->State.mxcsr |= ExtraFlags;
    return MakeResult(SelectedNaN, ExtraFlags);
  }

  LeftBits = ApplyDAZ(LeftBits, MXCSR);
  if (UsesRightOperand) {
    RightBits = ApplyDAZ(RightBits, MXCSR);
  }
  const bool SkipDenormalOperand =
    (SSEOperation == WasmSSEOperation::Divide && (RightBits & ~SignMask) == 0) ||
    (SSEOperation == WasmSSEOperation::SquareRoot && (LeftBits & SignMask) != 0 && (LeftBits & ~SignMask) != 0);
  if (!SkipDenormalOperand && (IsSubnormal(LeftBits) || (UsesRightOperand && IsSubnormal(RightBits)))) {
    ExtraFlags |= MXCSRDenormal;
  }

  auto State = SSEFloatDetail::FinalRoundingState(MXCSR);
  const auto GuestRoundingMode = State.roundingMode;
  const float128_t Left = ToF128(State, LeftBits);
  const float128_t Right = UsesRightOperand ? ToF128(State, RightBits) : float128_t {};

  // f128 has 113 significant bits, enough to hold every f64 product exactly.
  // Odd rounding preserves a sticky bit for divide/sqrt before the one guest
  // rounding step back to f64.
  State.roundingMode = softfloat_round_odd;
  const float128_t Intermediate = SSEFloatDetail::Intermediate(State, SSEOperation, Left, Right);
  State.roundingMode = GuestRoundingMode;
  float64_t Result = f128_to_f64(&State, Intermediate);
  const bool TinyBeforeRounding = IsNonzeroTinyF64Value(Intermediate);

  if (IsExactZeroCancellation(SSEOperation, LeftBits, RightBits)) {
    // With equal-magnitude operands of opposite effective signs, x86 chooses
    // -0 only for round-down; the other MXCSR modes produce +0.
    Result.v = GuestRoundingMode == softfloat_round_min ? SignMask : 0;
  }

  uint32_t NewFlags = SSEFloatDetail::MXCSRFlags(State.exceptionFlags) | ExtraFlags;
  const bool UnderflowDetected = (NewFlags & MXCSRUnderflow) != 0 || TinyBeforeRounding;
  if (!(MXCSR & MXCSRUnderflowMask) && UnderflowDetected) {
    // With UE unmasked, x86 raises the underflow fault before committing the
    // result. Exact tiny results also trigger UE; the exception path prevents
    // this provisional result from being written to the destination.
    NewFlags |= MXCSRUnderflow;
  } else if ((MXCSR & MXCSRFTZ) && TinyBeforeRounding) {
    // FTZ tests tininess before f64 rounding. A value just below min-normal
    // can round up to min-normal normally but still flush to signed zero.
    Result.v &= SignMask;
    NewFlags |= MXCSRUnderflow | MXCSRPrecision;
  }

  // On unmasked OE/UE, x86-64 rounds the intermediate to 53-bit precision with
  // unbounded exponent; clear PE on exact overflow/underflow and keep it on
  // inexact overflow/underflow.
  const bool UnmaskedOverflow = (NewFlags & MXCSROverflow) != 0 && (MXCSR & MXCSROverflowMask) == 0;
  const bool UnmaskedUnderflow = (NewFlags & MXCSRUnderflow) != 0 && (MXCSR & MXCSRUnderflowMask) == 0;
  if (UnmaskedOverflow || UnmaskedUnderflow) {
    if (IsExactF64Significand(Intermediate)) {
      NewFlags &= ~MXCSRPrecision;
    } else {
      NewFlags |= MXCSRPrecision;
    }
  }
  NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(Result.v, NewFlags);
}

} // namespace FEXCore::CPU
