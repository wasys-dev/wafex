// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::X87BinaryUnmasked {

struct Ext80Parts {
  uint16_t Sign;
  uint16_t Exponent;
  uint64_t Significand;
};

enum class RescaleMode : uint8_t {
  None = 0,
  ReevaluateOperands = 1,
  ExactResultShift = 2,
};

struct RescaledBinaryPlan {
  RescaleMode Mode = RescaleMode::None;
  Ext80Parts Left {};
  Ext80Parts Right {};
  Ext80Parts ExactResult {};
};

inline constexpr int32_t UnmaskedExponentBiasAdjust = 24576; // +/- 3 * 2^13 per x86 SDM.
inline constexpr int32_t UnmaskedHalfBiasAdjust = 12288;
inline constexpr int32_t StickySurrogateExpGap = 200;
inline constexpr uint64_t Ext80IntegerBit = UINT64_C(0x8000000000000000);

constexpr bool IsFiniteNonZero(const Ext80Parts& Value) noexcept {
  return Value.Exponent < 0x7fffu && (Value.Exponent != 0 || Value.Significand != 0);
}

constexpr bool IsZero(const Ext80Parts& Value) noexcept {
  return Value.Exponent == 0 && Value.Significand == 0;
}

constexpr bool IsValidNormalizedExp(int32_t Exp) noexcept {
  return Exp >= 1 && Exp <= 0x7ffe;
}

struct NormalizedExt80 {
  uint16_t Sign;
  int32_t BiasedExp;
  uint64_t Significand;
};

constexpr NormalizedExt80 NormalizeFiniteNonZero(const Ext80Parts& Value) noexcept {
  if (Value.Exponent != 0) {
    return {static_cast<uint16_t>(Value.Sign & 1u), static_cast<int32_t>(Value.Exponent), Value.Significand};
  }
  const int Shift = std::countl_zero(Value.Significand);
  return {static_cast<uint16_t>(Value.Sign & 1u), 1 - Shift, Value.Significand << Shift};
}

constexpr Ext80Parts PackNormal(const NormalizedExt80& Value, int32_t Exp) noexcept {
  return {static_cast<uint16_t>(Value.Sign & 1u), static_cast<uint16_t>(Exp), Value.Significand};
}

// Builds exact x87 unmasked overflow/underflow exponent-adjusted inputs (or an
// exact shifted result for cancellation underflow) matching Intel/AMD SDM
// Vol. 1 §4.9.1.4/§4.9.1.5 (+/-24576 bias adjustment).
// OpKind: 0=Add, 1=Sub, 2=Mul, 3=Div.
constexpr RescaledBinaryPlan BuildRescalePlan(uint8_t OpKind, const Ext80Parts& RawLeft, const Ext80Parts& RawRight,
                                            const Ext80Parts& UnroundedResult, bool IsOverflow) noexcept {
  RescaledBinaryPlan Plan {};
  if (RawLeft.Exponent == 0x7fffu || RawRight.Exponent == 0x7fffu) {
    return Plan;
  }

  if (OpKind == 2 || OpKind == 3) {
    if (!IsFiniteNonZero(RawLeft) || !IsFiniteNonZero(RawRight)) {
      return Plan;
    }
    const auto NormL = NormalizeFiniteNonZero(RawLeft);
    const auto NormR = NormalizeFiniteNonZero(RawRight);
    int32_t NewExpL = NormL.BiasedExp;
    int32_t NewExpR = NormR.BiasedExp;
    if (OpKind == 2) {
      const int32_t Half = IsOverflow ? -UnmaskedHalfBiasAdjust : UnmaskedHalfBiasAdjust;
      NewExpL += Half;
      NewExpR += Half;
    } else {
      const int32_t Half = IsOverflow ? -UnmaskedHalfBiasAdjust : UnmaskedHalfBiasAdjust;
      NewExpL += Half;
      NewExpR -= Half;
    }
    if (!IsValidNormalizedExp(NewExpL) || !IsValidNormalizedExp(NewExpR)) {
      return Plan;
    }
    Plan.Mode = RescaleMode::ReevaluateOperands;
    Plan.Left = PackNormal(NormL, NewExpL);
    Plan.Right = PackNormal(NormR, NewExpR);
    return Plan;
  }

  if (OpKind != 0 && OpKind != 1) {
    return Plan;
  }

  const bool ZeroL = IsZero(RawLeft);
  const bool ZeroR = IsZero(RawRight);
  if (ZeroL && ZeroR) {
    return Plan;
  }

  const int32_t Shift = IsOverflow ? -UnmaskedExponentBiasAdjust : UnmaskedExponentBiasAdjust;
  if (ZeroL || ZeroR) {
    const auto& NonZero = ZeroL ? RawRight : RawLeft;
    const auto NormNZ = NormalizeFiniteNonZero(NonZero);
    const int32_t NewExp = NormNZ.BiasedExp + Shift;
    if (!IsValidNormalizedExp(NewExp)) {
      return Plan;
    }
    Plan.Mode = RescaleMode::ReevaluateOperands;
    Plan.Left = ZeroL ? RawLeft : PackNormal(NormNZ, NewExp);
    Plan.Right = ZeroR ? RawRight : PackNormal(NormNZ, NewExp);
    return Plan;
  }

  const auto NormL = NormalizeFiniteNonZero(RawLeft);
  const auto NormR = NormalizeFiniteNonZero(RawRight);
  const int32_t MaxExp = NormL.BiasedExp > NormR.BiasedExp ? NormL.BiasedExp : NormR.BiasedExp;

  if (!IsOverflow && MaxExp > (0x7ffe - UnmaskedExponentBiasAdjust)) {
    // Underflow via near-exact cancellation of larger normals is exact in 64-bit
    // ext80 (Sterbenz); shift the unrounded tiny result by +24576 with PE=0, C1=0.
    if (!IsFiniteNonZero(UnroundedResult)) {
      return Plan;
    }
    const auto NormRes = NormalizeFiniteNonZero(UnroundedResult);
    const int32_t NewResExp = NormRes.BiasedExp + UnmaskedExponentBiasAdjust;
    if (!IsValidNormalizedExp(NewResExp)) {
      return Plan;
    }
    Plan.Mode = RescaleMode::ExactResultShift;
    Plan.ExactResult = PackNormal(NormRes, NewResExp);
    return Plan;
  }

  const int32_t ScaledMax = MaxExp + Shift;
  if (!IsValidNormalizedExp(ScaledMax)) {
    return Plan;
  }

  auto ScaleAddend = [&](const NormalizedExt80& Norm) noexcept -> Ext80Parts {
    const int32_t Gap = MaxExp - Norm.BiasedExp;
    if (Gap > StickySurrogateExpGap) {
      // Preserve exact sign & nonzero sticky magnitude for any PC in {24,53,64}
      // and any RC in {RN,RD,RU,RZ} without risking exponent underflow.
      const int32_t SurrogateExp = ScaledMax - StickySurrogateExpGap;
      if (IsValidNormalizedExp(SurrogateExp)) {
        return {Norm.Sign, static_cast<uint16_t>(SurrogateExp), Ext80IntegerBit};
      }
    }
    return PackNormal(Norm, Norm.BiasedExp + Shift);
  };

  const Ext80Parts ScaledL = ScaleAddend(NormL);
  const Ext80Parts ScaledR = ScaleAddend(NormR);
  if (!IsValidNormalizedExp(ScaledL.Exponent) || !IsValidNormalizedExp(ScaledR.Exponent)) {
    return Plan;
  }
  Plan.Mode = RescaleMode::ReevaluateOperands;
  Plan.Left = ScaledL;
  Plan.Right = ScaledR;
  return Plan;
}

struct BinaryStackTagCheck {
  bool Underflow = false;
  bool UnmaskedInvalid = false;
  bool WriteIndefinite = false;
  bool Pop = false;
  bool C1 = false;
};

// Evaluates x87 register-stack operand tag validity for Wasm64 CommitX87BinaryStack.
// On stack underflow (empty Src1 or Src2): sets SF=1, IE=1, C1=0; unmasked IM=0
// suppresses committing indefinite and popping (sets ES/B pending exception).
constexpr BinaryStackTagCheck CheckBinaryStackEmptyTag(uint8_t AbridgedFTW, unsigned Src1Slot, unsigned Src2Slot,
                                                       uint16_t FCW) noexcept {
  const bool Src1Empty = (AbridgedFTW & (1u << (Src1Slot & 7u))) == 0;
  const bool Src2Empty = (AbridgedFTW & (1u << (Src2Slot & 7u))) == 0;
  if (!Src1Empty && !Src2Empty) {
    return {};
  }
  const bool UnmaskedIM = (FCW & 0x0001u) == 0;
  return {true, UnmaskedIM, !UnmaskedIM, !UnmaskedIM, false};
}

} // namespace FEXCore::CPU::X87BinaryUnmasked
