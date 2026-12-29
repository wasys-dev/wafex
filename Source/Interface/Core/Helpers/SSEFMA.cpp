// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SSEFMA.h"

#include "SSEFloatCommon.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU {
namespace {
  constexpr uint32_t MXCSRInvalid = 1U << 0;
  constexpr uint32_t MXCSRDenormal = 1U << 1;
  constexpr uint32_t MXCSROverflow = 1U << 3;
  constexpr uint32_t MXCSRUnderflow = 1U << 4;
  constexpr uint32_t MXCSRPrecision = 1U << 5;
  constexpr uint32_t MXCSRDAZ = 1U << 6;
  constexpr uint32_t MXCSROverflowMask = 1U << 10;
  constexpr uint32_t MXCSRUnderflowMask = 1U << 11;
  constexpr uint32_t MXCSRFTZ = 1U << 15;

  constexpr uint32_t F32SignMask = 0x80000000U;
  constexpr uint32_t F32ExponentMask = 0x7f800000U;
  constexpr uint32_t F32FractionMask = 0x007fffffU;
  constexpr uint32_t F32QuietNaNMask = 0x00400000U;

  constexpr uint64_t F64SignMask = UINT64_C(0x8000000000000000);
  constexpr uint64_t F64ExponentMask = UINT64_C(0x7ff0000000000000);
  constexpr uint64_t F64FractionMask = UINT64_C(0x000fffffffffffff);
  constexpr uint64_t F64QuietNaNMask = UINT64_C(0x0008000000000000);
  constexpr uint64_t F128SignMask = UINT64_C(0x8000000000000000);
  constexpr uint64_t F128F32MinimumNormalHigh = UINT64_C(0x3f81000000000000);
  constexpr uint64_t F128F64MinimumNormalHigh = UINT64_C(0x3c01000000000000);

  struct OperationSigns {
    bool NegateProduct;
    bool SubtractAddend;
  };

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm SSE FMA operation {}", Operation);
  }

  OperationSigns DecodeOperation(uint32_t Operation) {
    switch (static_cast<WasmSSEFMAOperation>(Operation)) {
    case WasmSSEFMAOperation::MultiplyAdd: return {false, false};
    case WasmSSEFMAOperation::MultiplySubtract: return {false, true};
    case WasmSSEFMAOperation::NegatedMultiplyAdd: return {true, false};
    case WasmSSEFMAOperation::NegatedMultiplySubtract: return {true, true};
    }
    UnknownOperation(Operation);
  }

  uint32_t ApplyUnmaskedExceptionPriority(uint32_t MXCSR, uint32_t Flags) {
    // Only unmasked operand exceptions (IE, DE) discard lower-priority flags.
    // Unmasked OE/UE preserve exact/inexact PE (matching Intel x86-64 FMA3).
    constexpr uint32_t StatusFlags[] = {MXCSRInvalid, MXCSRDenormal};
    for (uint32_t Index = 0; Index < 2; ++Index) {
      if ((Flags & StatusFlags[Index]) != 0 && (MXCSR & (1U << (Index + 7))) == 0) {
        const uint32_t LowerPriorityFlags = 0x3fU & ~((1U << (Index + 1)) - 1);
        return Flags & ~LowerPriorityFlags;
      }
    }
    return Flags;
  }

  bool IsExactF32Significand(float128_t Value) {
    // All finite f32 overflow/underflow FMA intermediates are normal in f128
    // (48 high fraction bits in v[1], 64 low bits in v[0]). Exact in 24-bit
    // significand iff the lower 25 bits of v[1] and all of v[0] are zero.
    return Value.v[0] == 0 && (Value.v[1] & UINT64_C(0x0000000001ffffff)) == 0;
  }

  bool IsExactF64Significand(float128_t Value) {
    // All finite f64 overflow/underflow FMA intermediates are normal in f128.
    // f64 keeps all 48 fraction bits of v[1] plus the top 4 bits of v[0].
    return (Value.v[0] & UINT64_C(0x0fffffffffffffff)) == 0;
  }

  WasmSSEResult MakeResult(uint64_t ResultBits, uint32_t NewFlags) {
    return std::bit_cast<WasmSSEResult>(std::array<uint64_t, 2> {ResultBits, NewFlags});
  }

  template<typename UInt>
  struct FloatTraits;

  template<>
  struct FloatTraits<uint32_t> {
    static constexpr uint32_t SignMask = F32SignMask;
    static constexpr uint32_t ExponentMask = F32ExponentMask;
    static constexpr uint32_t FractionMask = F32FractionMask;
    static constexpr uint32_t QuietNaNMask = F32QuietNaNMask;
  };

  template<>
  struct FloatTraits<uint64_t> {
    static constexpr uint64_t SignMask = F64SignMask;
    static constexpr uint64_t ExponentMask = F64ExponentMask;
    static constexpr uint64_t FractionMask = F64FractionMask;
    static constexpr uint64_t QuietNaNMask = F64QuietNaNMask;
  };

  template<typename UInt>
  bool IsSubnormal(UInt Bits) {
    return (Bits & FloatTraits<UInt>::ExponentMask) == 0 && (Bits & FloatTraits<UInt>::FractionMask) != 0;
  }

  template<typename UInt>
  bool IsNaN(UInt Bits) {
    return (Bits & FloatTraits<UInt>::ExponentMask) == FloatTraits<UInt>::ExponentMask &&
           (Bits & FloatTraits<UInt>::FractionMask) != 0;
  }

  template<typename UInt>
  bool IsSignalingNaN(UInt Bits) {
    return IsNaN(Bits) && (Bits & FloatTraits<UInt>::QuietNaNMask) == 0;
  }

  template<typename UInt>
  UInt ApplyDAZ(UInt Bits) {
    return IsSubnormal(Bits) ? Bits & FloatTraits<UInt>::SignMask : Bits;
  }

  bool IsF128Zero(float128_t Value) {
    return (Value.v[1] & ~F128SignMask) == 0 && Value.v[0] == 0;
  }

  bool IsNonzeroTinyF32Value(float128_t Value) {
    const uint64_t MagnitudeHigh = Value.v[1] & ~F128SignMask;
    const bool Nonzero = MagnitudeHigh != 0 || Value.v[0] != 0;
    return Nonzero && MagnitudeHigh < F128F32MinimumNormalHigh;
  }

  bool IsNonzeroTinyF64Value(float128_t Value) {
    const uint64_t MagnitudeHigh = Value.v[1] & ~F128SignMask;
    const bool Nonzero = MagnitudeHigh != 0 || Value.v[0] != 0;
    return Nonzero && MagnitudeHigh < F128F64MinimumNormalHigh;
  }

  float128_t ToF128(softfloat_state& State, uint32_t Bits) {
    return f32_to_f128(&State, float32_t {.v = Bits});
  }

  float128_t ToF128(softfloat_state& State, uint64_t Bits) {
    const float64_t F64 {.v = Bits};
    return extF80_to_f128(&State, f64_to_extF80(&State, F64));
  }

  template<typename UInt>
  void FixExactZeroSign(float128_t& Value, UInt LeftBits, UInt RightBits, UInt AddendBits, uint32_t RoundingMode) {
    if (!IsF128Zero(Value)) {
      return;
    }

    constexpr UInt SignMask = FloatTraits<UInt>::SignMask;
    const bool ProductZero = (LeftBits & ~SignMask) == 0 || (RightBits & ~SignMask) == 0;
    const bool AddendZero = (AddendBits & ~SignMask) == 0;
    const bool ProductNegative = ((LeftBits ^ RightBits) & SignMask) != 0;
    const bool AddendNegative = (AddendBits & SignMask) != 0;

    const bool Negative = ProductZero && AddendZero && ProductNegative == AddendNegative ? ProductNegative
                                                                                           : RoundingMode == softfloat_round_min;
    Value.v[1] = Negative ? F128SignMask : 0;
  }

  template<typename UInt>
  bool IsInvalidFMA(UInt Left, UInt Right, UInt Addend) {
    constexpr UInt SignMask = FloatTraits<UInt>::SignMask;
    constexpr UInt ExponentMask = FloatTraits<UInt>::ExponentMask;
    constexpr UInt FractionMask = FloatTraits<UInt>::FractionMask;
    const bool LeftInf = (Left & ExponentMask) == ExponentMask && (Left & FractionMask) == 0;
    const bool RightInf = (Right & ExponentMask) == ExponentMask && (Right & FractionMask) == 0;
    const bool LeftZero = (Left & ~SignMask) == 0;
    const bool RightZero = (Right & ~SignMask) == 0;
    if ((LeftInf && RightZero) || (RightInf && LeftZero)) {
      return true;
    }

    const bool AddendInf = (Addend & ExponentMask) == ExponentMask && (Addend & FractionMask) == 0;
    const bool ProductInf = LeftInf || RightInf;
    const bool ProductNegative = ((Left ^ Right) & SignMask) != 0;
    const bool AddendNegative = (Addend & SignMask) != 0;
    return ProductInf && AddendInf && ProductNegative != AddendNegative;
  }

  void RequireFrame(FEXCore::Core::CpuStateFrame* Frame, const char* Name) {
    if (Frame == nullptr) {
      ERROR_AND_DIE_FMT("{} called without a CPU state frame", Name);
    }
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult WafexSSEFMA32(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits) {
  RequireFrame(Frame, "WafexSSEFMA32");
  if (Operation > static_cast<uint32_t>(WasmSSEFMAOperation::NegatedMultiplySubtract)) {
    UnknownOperation(Operation);
  }
  const OperationSigns Signs = DecodeOperation(Operation);
  const uint32_t MXCSR = Frame->State.mxcsr;
  const uint32_t OriginalLeft = static_cast<uint32_t>(LeftBits);
  const uint32_t OriginalRight = static_cast<uint32_t>(RightBits);
  const uint32_t OriginalAddend = static_cast<uint32_t>(AddendBits);

  const bool LeftNaN = IsNaN(OriginalLeft);
  const bool RightNaN = IsNaN(OriginalRight);
  const bool AddendNaN = IsNaN(OriginalAddend);
  if (LeftNaN || RightNaN || AddendNaN) {
    const uint32_t SelectedNaN = LeftNaN ? OriginalLeft : RightNaN ? OriginalRight : OriginalAddend;
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(
      MXCSR, (IsSignalingNaN(OriginalLeft) || IsSignalingNaN(OriginalRight) || IsSignalingNaN(OriginalAddend))
               ? MXCSRInvalid
               : 0);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(SelectedNaN | F32QuietNaNMask, NewFlags);
  }

  const bool DAZ = (MXCSR & MXCSRDAZ) != 0;
  uint32_t Left = DAZ ? ApplyDAZ(OriginalLeft) : OriginalLeft;
  uint32_t Right = DAZ ? ApplyDAZ(OriginalRight) : OriginalRight;
  uint32_t Addend = DAZ ? ApplyDAZ(OriginalAddend) : OriginalAddend;
  if (Signs.NegateProduct) Left ^= F32SignMask;
  if (Signs.SubtractAddend) Addend ^= F32SignMask;

  if (IsInvalidFMA(Left, Right, Addend)) {
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, MXCSRInvalid);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(UINT32_C(0xffc00000), NewFlags);
  }

  uint32_t ExtraFlags = 0;
  if (!DAZ && (IsSubnormal(OriginalLeft) || IsSubnormal(OriginalRight) || IsSubnormal(OriginalAddend))) {
    ExtraFlags |= MXCSRDenormal;
  }

  softfloat_state State = SSEFloatDetail::FinalRoundingState(MXCSR);
  const uint8_t GuestRoundingMode = State.roundingMode;
  State.roundingMode = softfloat_round_odd;
  // An f32 product needs at most 48 significant bits and an f64 product at
  // most 106, so this f128 multiplication is exact. The odd-rounded f128 add
  // is the only intermediate rounding and preserves a sticky bit for the
  // final target-precision conversion, giving fused f32/f64 semantics.
  const float128_t Product = f128_mul(&State, ToF128(State, Left), ToF128(State, Right));
  float128_t Intermediate = f128_add(&State, Product, ToF128(State, Addend));
  FixExactZeroSign(Intermediate, Left, Right, Addend, GuestRoundingMode);
  State.roundingMode = GuestRoundingMode;
  const uint32_t ResultBits = static_cast<uint32_t>(f128_to_f32(&State, Intermediate).v);
  const bool TinyBeforeRounding = IsNonzeroTinyF32Value(Intermediate);

  uint32_t NewFlags = SSEFloatDetail::MXCSRFlags(State.exceptionFlags) | ExtraFlags;
  uint32_t FinalBits = ResultBits;
  const bool UnderflowDetected = (NewFlags & MXCSRUnderflow) != 0 || TinyBeforeRounding;
  if ((MXCSR & MXCSRUnderflowMask) == 0 && UnderflowDetected) {
    NewFlags |= MXCSRUnderflow;
  } else if ((MXCSR & MXCSRFTZ) != 0 && TinyBeforeRounding) {
    FinalBits &= F32SignMask;
    NewFlags |= MXCSRUnderflow | MXCSRPrecision;
  }

  // On unmasked OE/UE, x86-64 rounds the intermediate to 24-bit precision with
  // unbounded exponent; clear PE on exact overflow/underflow and keep it on
  // inexact overflow/underflow.
  const bool UnmaskedOverflow = (NewFlags & MXCSROverflow) != 0 && (MXCSR & MXCSROverflowMask) == 0;
  const bool UnmaskedUnderflow = (NewFlags & MXCSRUnderflow) != 0 && (MXCSR & MXCSRUnderflowMask) == 0;
  if (UnmaskedOverflow || UnmaskedUnderflow) {
    if (IsExactF32Significand(Intermediate)) {
      NewFlags &= ~MXCSRPrecision;
    } else {
      NewFlags |= MXCSRPrecision;
    }
  }

  NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(FinalBits, NewFlags);
}

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult WafexSSEFMA64(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits) {
  RequireFrame(Frame, "WafexSSEFMA64");
  if (Operation > static_cast<uint32_t>(WasmSSEFMAOperation::NegatedMultiplySubtract)) {
    UnknownOperation(Operation);
  }
  const OperationSigns Signs = DecodeOperation(Operation);
  const uint32_t MXCSR = Frame->State.mxcsr;

  const bool LeftNaN = IsNaN(LeftBits);
  const bool RightNaN = IsNaN(RightBits);
  const bool AddendNaN = IsNaN(AddendBits);
  if (LeftNaN || RightNaN || AddendNaN) {
    const uint64_t SelectedNaN = LeftNaN ? LeftBits : RightNaN ? RightBits : AddendBits;
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(
      MXCSR, (IsSignalingNaN(LeftBits) || IsSignalingNaN(RightBits) || IsSignalingNaN(AddendBits))
               ? MXCSRInvalid
               : 0);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(SelectedNaN | F64QuietNaNMask, NewFlags);
  }

  const bool DAZ = (MXCSR & MXCSRDAZ) != 0;
  uint64_t Left = DAZ ? ApplyDAZ(LeftBits) : LeftBits;
  uint64_t Right = DAZ ? ApplyDAZ(RightBits) : RightBits;
  uint64_t Addend = DAZ ? ApplyDAZ(AddendBits) : AddendBits;
  if (Signs.NegateProduct) Left ^= F64SignMask;
  if (Signs.SubtractAddend) Addend ^= F64SignMask;

  if (IsInvalidFMA(Left, Right, Addend)) {
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, MXCSRInvalid);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(UINT64_C(0xfff8000000000000), NewFlags);
  }

  uint32_t ExtraFlags = 0;
  if (!DAZ && (IsSubnormal(LeftBits) || IsSubnormal(RightBits) || IsSubnormal(AddendBits))) {
    ExtraFlags |= MXCSRDenormal;
  }

  softfloat_state State = SSEFloatDetail::FinalRoundingState(MXCSR);
  const uint8_t GuestRoundingMode = State.roundingMode;
  State.roundingMode = softfloat_round_odd;
  // f64 product precision (at most 106 bits) fits exactly in f128's 113 bits;
  // odd-rounded addition supplies the sole intermediate rounding and sticky
  // information needed for the final f64 rounding.
  const float128_t Product = f128_mul(&State, ToF128(State, Left), ToF128(State, Right));
  float128_t Intermediate = f128_add(&State, Product, ToF128(State, Addend));
  FixExactZeroSign(Intermediate, Left, Right, Addend, GuestRoundingMode);
  State.roundingMode = GuestRoundingMode;
  float64_t Result = f128_to_f64(&State, Intermediate);
  const bool TinyBeforeRounding = IsNonzeroTinyF64Value(Intermediate);

  uint32_t NewFlags = SSEFloatDetail::MXCSRFlags(State.exceptionFlags) | ExtraFlags;
  if ((MXCSR & MXCSRUnderflowMask) == 0 && ((NewFlags & MXCSRUnderflow) != 0 || TinyBeforeRounding)) {
    NewFlags |= MXCSRUnderflow;
  } else if ((MXCSR & MXCSRFTZ) != 0 && TinyBeforeRounding) {
    Result.v &= F64SignMask;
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
