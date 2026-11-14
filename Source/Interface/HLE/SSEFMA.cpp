// SPDX-License-Identifier: MIT
#include "FEXWasm/SSEFMA.h"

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
    constexpr uint32_t StatusFlags[] = {MXCSRInvalid, MXCSRDenormal, 1U << 2, MXCSROverflow, MXCSRUnderflow, MXCSRPrecision};
    for (uint32_t Index = 0; Index < 6; ++Index) {
      if ((Flags & StatusFlags[Index]) != 0 && (MXCSR & (1U << (Index + 7))) == 0) {
        const uint32_t LowerPriorityFlags = 0x3fU & ~((1U << (Index + 1)) - 1);
        return Flags & ~LowerPriorityFlags;
      }
    }
    return Flags;
  }

  WasmSSEResult MakeResult(uint64_t ResultBits, uint32_t NewFlags) {
    return std::bit_cast<WasmSSEResult>(std::array<uint64_t, 2> {ResultBits, NewFlags});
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

  uint32_t ApplyF32DAZ(uint32_t Bits) {
    return IsF32Subnormal(Bits) ? Bits & F32SignMask : Bits;
  }

  bool IsF64Subnormal(uint64_t Bits) {
    return (Bits & F64ExponentMask) == 0 && (Bits & F64FractionMask) != 0;
  }

  bool IsF64NaN(uint64_t Bits) {
    return (Bits & F64ExponentMask) == F64ExponentMask && (Bits & F64FractionMask) != 0;
  }

  bool IsF64SignalingNaN(uint64_t Bits) {
    return IsF64NaN(Bits) && (Bits & F64QuietNaNMask) == 0;
  }

  uint64_t ApplyF64DAZ(uint64_t Bits) {
    return IsF64Subnormal(Bits) ? Bits & F64SignMask : Bits;
  }

  bool IsF128Zero(float128_t Value) {
    return (Value.v[1] & ~F128SignMask) == 0 && Value.v[0] == 0;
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

  void FixExactZeroSign(float128_t& Value, uint32_t LeftBits, uint32_t RightBits, uint32_t AddendBits, uint32_t RoundingMode) {
    if (!IsF128Zero(Value)) {
      return;
    }

    const bool ProductZero = (LeftBits & ~F32SignMask) == 0 || (RightBits & ~F32SignMask) == 0;
    const bool AddendZero = (AddendBits & ~F32SignMask) == 0;
    const bool ProductNegative = ((LeftBits ^ RightBits) & F32SignMask) != 0;
    const bool AddendNegative = (AddendBits & F32SignMask) != 0;

    const bool Negative = ProductZero && AddendZero && ProductNegative == AddendNegative ? ProductNegative
                                                                                           : RoundingMode == softfloat_round_min;
    Value.v[1] = Negative ? F128SignMask : 0;
  }

  void FixExactZeroSign(float128_t& Value, uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits, uint32_t RoundingMode) {
    if (!IsF128Zero(Value)) {
      return;
    }

    const bool ProductZero = (LeftBits & ~F64SignMask) == 0 || (RightBits & ~F64SignMask) == 0;
    const bool AddendZero = (AddendBits & ~F64SignMask) == 0;
    const bool ProductNegative = ((LeftBits ^ RightBits) & F64SignMask) != 0;
    const bool AddendNegative = (AddendBits & F64SignMask) != 0;

    const bool Negative = ProductZero && AddendZero && ProductNegative == AddendNegative ? ProductNegative
                                                                                           : RoundingMode == softfloat_round_min;
    Value.v[1] = Negative ? F128SignMask : 0;
  }

  bool IsInvalidFMA32(uint32_t Left, uint32_t Right, uint32_t Addend) {
    const bool LeftInf = (Left & F32ExponentMask) == F32ExponentMask && (Left & F32FractionMask) == 0;
    const bool RightInf = (Right & F32ExponentMask) == F32ExponentMask && (Right & F32FractionMask) == 0;
    const bool LeftZero = (Left & ~F32SignMask) == 0;
    const bool RightZero = (Right & ~F32SignMask) == 0;
    if ((LeftInf && RightZero) || (RightInf && LeftZero)) {
      return true;
    }

    const bool AddendInf = (Addend & F32ExponentMask) == F32ExponentMask && (Addend & F32FractionMask) == 0;
    const bool ProductInf = LeftInf || RightInf;
    const bool ProductNegative = ((Left ^ Right) & F32SignMask) != 0;
    const bool AddendNegative = (Addend & F32SignMask) != 0;
    return ProductInf && AddendInf && ProductNegative != AddendNegative;
  }

  bool IsInvalidFMA64(uint64_t Left, uint64_t Right, uint64_t Addend) {
    const bool LeftInf = (Left & F64ExponentMask) == F64ExponentMask && (Left & F64FractionMask) == 0;
    const bool RightInf = (Right & F64ExponentMask) == F64ExponentMask && (Right & F64FractionMask) == 0;
    const bool LeftZero = (Left & ~F64SignMask) == 0;
    const bool RightZero = (Right & ~F64SignMask) == 0;
    if ((LeftInf && RightZero) || (RightInf && LeftZero)) {
      return true;
    }

    const bool AddendInf = (Addend & F64ExponentMask) == F64ExponentMask && (Addend & F64FractionMask) == 0;
    const bool ProductInf = LeftInf || RightInf;
    const bool ProductNegative = ((Left ^ Right) & F64SignMask) != 0;
    const bool AddendNegative = (Addend & F64SignMask) != 0;
    return ProductInf && AddendInf && ProductNegative != AddendNegative;
  }

  void RequireFrame(FEXCore::Core::CpuStateFrame* Frame, const char* Name) {
    if (Frame == nullptr || Frame->Thread == nullptr) {
      ERROR_AND_DIE_FMT("{} called without an active FEX thread", Name);
    }
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult FEXWasmSSEFMA32(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits) {
  RequireFrame(Frame, "FEXWasmSSEFMA32");
  if (Operation > static_cast<uint32_t>(WasmSSEFMAOperation::NegatedMultiplySubtract)) {
    UnknownOperation(Operation);
  }
  const OperationSigns Signs = DecodeOperation(Operation);
  const uint32_t MXCSR = Frame->State.mxcsr;
  const uint32_t OriginalLeft = static_cast<uint32_t>(LeftBits);
  const uint32_t OriginalRight = static_cast<uint32_t>(RightBits);
  const uint32_t OriginalAddend = static_cast<uint32_t>(AddendBits);

  const bool LeftNaN = IsF32NaN(OriginalLeft);
  const bool RightNaN = IsF32NaN(OriginalRight);
  const bool AddendNaN = IsF32NaN(OriginalAddend);
  if (LeftNaN || RightNaN || AddendNaN) {
    const uint32_t SelectedNaN = LeftNaN ? OriginalLeft : RightNaN ? OriginalRight : OriginalAddend;
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(
      MXCSR, (IsF32SignalingNaN(OriginalLeft) || IsF32SignalingNaN(OriginalRight) || IsF32SignalingNaN(OriginalAddend))
               ? MXCSRInvalid
               : 0);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(SelectedNaN | F32QuietNaNMask, NewFlags);
  }

  const bool DAZ = (MXCSR & MXCSRDAZ) != 0;
  uint32_t Left = DAZ ? ApplyF32DAZ(OriginalLeft) : OriginalLeft;
  uint32_t Right = DAZ ? ApplyF32DAZ(OriginalRight) : OriginalRight;
  uint32_t Addend = DAZ ? ApplyF32DAZ(OriginalAddend) : OriginalAddend;
  if (Signs.NegateProduct) Left ^= F32SignMask;
  if (Signs.SubtractAddend) Addend ^= F32SignMask;

  if (IsInvalidFMA32(Left, Right, Addend)) {
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, MXCSRInvalid);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(UINT32_C(0xffc00000), NewFlags);
  }

  uint32_t ExtraFlags = 0;
  if (!DAZ && (IsF32Subnormal(OriginalLeft) || IsF32Subnormal(OriginalRight) || IsF32Subnormal(OriginalAddend))) {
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

  uint32_t NewFlags = SSEFloatDetail::MXCSRFlags(State.exceptionFlags) | ExtraFlags;
  uint32_t FinalBits = ResultBits;
  const bool UnderflowDetected = (NewFlags & MXCSRUnderflow) != 0 || IsF32Subnormal(ResultBits);
  if ((MXCSR & MXCSRUnderflowMask) == 0 && UnderflowDetected) {
    NewFlags |= MXCSRUnderflow;
  } else if ((MXCSR & MXCSRFTZ) != 0 && IsF32Subnormal(ResultBits)) {
    FinalBits &= F32SignMask;
    NewFlags |= MXCSRUnderflow | MXCSRPrecision;
  }

  NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(FinalBits, NewFlags);
}

extern "C" FEX_DEFAULT_VISIBILITY WasmSSEResult FEXWasmSSEFMA64(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits) {
  RequireFrame(Frame, "FEXWasmSSEFMA64");
  if (Operation > static_cast<uint32_t>(WasmSSEFMAOperation::NegatedMultiplySubtract)) {
    UnknownOperation(Operation);
  }
  const OperationSigns Signs = DecodeOperation(Operation);
  const uint32_t MXCSR = Frame->State.mxcsr;

  const bool LeftNaN = IsF64NaN(LeftBits);
  const bool RightNaN = IsF64NaN(RightBits);
  const bool AddendNaN = IsF64NaN(AddendBits);
  if (LeftNaN || RightNaN || AddendNaN) {
    const uint64_t SelectedNaN = LeftNaN ? LeftBits : RightNaN ? RightBits : AddendBits;
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(
      MXCSR, (IsF64SignalingNaN(LeftBits) || IsF64SignalingNaN(RightBits) || IsF64SignalingNaN(AddendBits))
               ? MXCSRInvalid
               : 0);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(SelectedNaN | F64QuietNaNMask, NewFlags);
  }

  const bool DAZ = (MXCSR & MXCSRDAZ) != 0;
  uint64_t Left = DAZ ? ApplyF64DAZ(LeftBits) : LeftBits;
  uint64_t Right = DAZ ? ApplyF64DAZ(RightBits) : RightBits;
  uint64_t Addend = DAZ ? ApplyF64DAZ(AddendBits) : AddendBits;
  if (Signs.NegateProduct) Left ^= F64SignMask;
  if (Signs.SubtractAddend) Addend ^= F64SignMask;

  if (IsInvalidFMA64(Left, Right, Addend)) {
    const uint32_t NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, MXCSRInvalid);
    Frame->State.mxcsr |= NewFlags;
    return MakeResult(UINT64_C(0xfff8000000000000), NewFlags);
  }

  uint32_t ExtraFlags = 0;
  if (!DAZ && (IsF64Subnormal(LeftBits) || IsF64Subnormal(RightBits) || IsF64Subnormal(AddendBits))) {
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

  NewFlags = ApplyUnmaskedExceptionPriority(MXCSR, NewFlags);
  Frame->State.mxcsr |= NewFlags;
  return MakeResult(Result.v, NewFlags);
}
} // namespace FEXCore::CPU
