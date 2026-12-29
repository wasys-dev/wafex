// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::X87Scale {
struct Ext80Value {
  uint16_t Sign {};
  uint16_t Exponent {};
  uint64_t Significand {};
};

inline constexpr uint64_t IntegerBit = uint64_t {1} << 63;
inline constexpr uint16_t InfinityExponent = 0x7fff;
inline constexpr int ExponentBias = 0x3fff;

inline constexpr Ext80Value IndefiniteExt80() {
  return {1, InfinityExponent, IntegerBit | (IntegerBit >> 1)};
}

inline bool IsUnsupportedExt80(const Ext80Value& Value) {
  return Value.Exponent != 0 && (Value.Significand >> 63) == 0;
}

inline bool IsDenormalExt80(const Ext80Value& Value) {
  return Value.Exponent == 0 && Value.Significand != 0;
}

inline int TruncatedExt80Scale(const Ext80Value& Value) {
  const int Exponent = static_cast<int>(Value.Exponent) - ExponentBias;
  if (Exponent < 0) {
    return 0;
  }
  const int Magnitude = Exponent >= 16 ? 65536 : static_cast<int>(Value.Significand >> (63 - Exponent));
  return Value.Sign ? -Magnitude : Magnitude;
}

inline void RecordX87Flag(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, unsigned FlagLoc, uint16_t MaskBit) {
  Frame->State.flags[FlagLoc] = 1;
  if ((FCW & MaskBit) == 0) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_ES_LOC] = 1;
    Frame->State.flags[FEXCore::X86State::X87FLAG_B_LOC] = 1;
  }
}

template<typename MulExt80Fn>
inline Ext80Value ScaleFiniteExt80(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, Ext80Value Value, const Ext80Value& Scale,
                                   MulExt80Fn&& MulExt80) {
  if (Value.Significand == 0) {
    return Value;
  }

  int Exponent = Value.Exponent;
  if (Exponent == 0) {
    const int Shift = std::countl_zero(Value.Significand);
    Value.Significand <<= Shift;
    Exponent = 1 - Shift;
  }
  Exponent += TruncatedExt80Scale(Scale);
  const auto Sign = Value.Sign;
  if (Exponent > 0 && Exponent < InfinityExponent) {
    return {Sign, static_cast<uint16_t>(Exponent), Value.Significand};
  }

  constexpr int UnmaskedBiasAdjust = 24576; // +/- 3 * 2^13 per Intel/AMD SDM.
  Ext80Value Factor;
  if (Exponent >= InfinityExponent) {
    if ((FCW & 0x0008u) == 0) {
      const int Adjusted = Exponent - UnmaskedBiasAdjust;
      if (Adjusted > 0 && Adjusted < InfinityExponent) {
        RecordX87Flag(Frame, FCW, FEXCore::X86State::X87FLAG_OE_LOC, 0x0008);
        return {Sign, static_cast<uint16_t>(Adjusted), Value.Significand};
      }
      Value = {Sign, InfinityExponent - 1, IntegerBit};
      Factor = {0, ExponentBias + 1, IntegerBit};
      const Ext80Value Out = MulExt80(static_cast<uint16_t>(FCW & ~0x0c00u), Value, Factor);
      Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 1;
      return Out;
    }
    Value = {Sign, InfinityExponent - 1, IntegerBit};
    Factor = {0, ExponentBias + 1, IntegerBit};
  } else if (Exponent <= 0 && (FCW & 0x0010u) == 0) {
    const int Adjusted = Exponent + UnmaskedBiasAdjust;
    if (Adjusted > 0 && Adjusted < InfinityExponent) {
      RecordX87Flag(Frame, FCW, FEXCore::X86State::X87FLAG_UE_LOC, 0x0010);
      return {Sign, static_cast<uint16_t>(Adjusted), Value.Significand};
    }
    Value = {Sign, 1, IntegerBit};
    Factor = {0, 1, IntegerBit};
    return MulExt80(static_cast<uint16_t>(FCW & ~0x0c00u), Value, Factor);
  } else if (Exponent <= -64) {
    Value = {Sign, 1, IntegerBit};
    Factor = {0, 1, IntegerBit};
  } else {
    Value = {Sign, static_cast<uint16_t>(Exponent + 64), Value.Significand};
    Factor = {0, ExponentBias - 64, IntegerBit};
  }
  return MulExt80(FCW, Value, Factor);
}

template<typename MulExt80Fn>
inline Ext80Value ScaleExt80(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, const Ext80Value& Value, const Ext80Value& Scale,
                             MulExt80Fn&& MulExt80) {
  using namespace FEXCore::X86State;
  const bool ValueInfinity = Value.Exponent == InfinityExponent && Value.Significand == IntegerBit;
  const bool ScaleInfinity = Scale.Exponent == InfinityExponent && Scale.Significand == IntegerBit;
  const bool ValueZero = Value.Exponent == 0 && Value.Significand == 0;

  if (IsUnsupportedExt80(Value) || IsUnsupportedExt80(Scale) ||
      (ScaleInfinity && (Scale.Sign ? ValueInfinity : ValueZero))) {
    RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
    return IndefiniteExt80();
  }
  if ((Value.Exponent == InfinityExponent && !ValueInfinity) ||
      (Scale.Exponent == InfinityExponent && !ScaleInfinity)) {
    return MulExt80(FCW, Value, Scale);
  }
  if (IsDenormalExt80(Value) || IsDenormalExt80(Scale)) {
    RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
  }
  if (ScaleInfinity) {
    return Scale.Sign ? Ext80Value {Value.Sign, 0, 0} : Ext80Value {Value.Sign, InfinityExponent, IntegerBit};
  }
  if (ValueInfinity) {
    return Value;
  }
  return ScaleFiniteExt80(Frame, FCW, Value, Scale, MulExt80);
}
} // namespace FEXCore::CPU::X87Scale
