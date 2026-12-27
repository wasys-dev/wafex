// SPDX-License-Identifier: MIT
#pragma once

#include "X87IntegerStore.h"
#include "X87UnaryEdgeState.h"

namespace FEXCore::CPU::X87IntegerEdge {

// Commits WafexSoftFloatToInteger flags (IE/PE, plus ES/B when unmasked) and
// returns the sign-extended 64-bit scalar result for 16/32/64-bit conversions.
// Note: EvaluateX87IntegerStore already suppresses PE whenever IE is raised.
inline uint64_t CommitScalarIntegerConversion(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW,
                                               X87IntegerStoreSize Size, const X87IntegerStoreResult& Result) noexcept {
  using namespace FEXCore::X86State;
  constexpr uint16_t Invalid = X87ExtractDetail::Invalid;
  constexpr uint16_t Precision = 0x20;

  if ((Result.Raised & Invalid) != 0) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
  }
  if ((Result.Raised & Precision) != 0) {
    Frame->State.flags[X87FLAG_PE_LOC] = 1;
  }
  if ((Result.Raised & ~FCW) != 0) {
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
  }

  switch (Size) {
  case X87IntegerStoreSize::Bits16: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(Result.Bits)));
  case X87IntegerStoreSize::Bits32: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(Result.Bits)));
  case X87IntegerStoreSize::Bits64: return Result.Bits;
  }
  return Result.Bits;
}

// Checks float32/float64 SNaN for FLD (raises IE and ES/B when IM is unmasked).
inline void RecordFloatLoadSNaN(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, bool IsSNaN) noexcept {
  using namespace FEXCore::X86State;
  if (!IsSNaN) {
    return;
  }
  Frame->State.flags[X87FLAG_IE_LOC] = 1;
  if ((FCW & 0x0001) == 0) {
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
  }
}

inline constexpr bool IsFloat32SNaN(uint32_t Bits) noexcept {
  return (Bits & 0x7f800000u) == 0x7f800000u && (Bits & 0x007fffffu) != 0 && (Bits & 0x00400000u) == 0;
}

inline constexpr bool IsFloat64SNaN(uint64_t Bits) noexcept {
  return (Bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (Bits & UINT64_C(0x000fffffffffffff)) != 0 && (Bits & UINT64_C(0x0008000000000000)) == 0;
}

// Checks ext80 unsupported encoding before FST/FSTP float32/float64 or FBSTP.
inline bool CheckUnsupportedExt80Store(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint64_t Significand,
                                       uint16_t SignExp) noexcept {
  using namespace FEXCore::X86State;
  const uint16_t Exponent = SignExp & X87UnaryEdge::MaxExponent;
  if (Exponent != 0 && (Significand & X87UnaryEdge::IntegerBit) == 0) {
    Frame->State.flags[X87FLAG_C1_LOC] = 0;
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
    }
    return true;
  }
  return false;
}

// Normalizes a finite non-NaN ext80 magnitude (handles zero, normal, pseudo-denormal, and denormal).
inline void NormalizeExt80Abs(uint64_t Sig, uint16_t Exp, uint64_t& OutSig, int32_t& OutExp) noexcept {
  Exp &= X87UnaryEdge::MaxExponent;
  if (Sig == 0) {
    OutSig = 0;
    OutExp = 0;
    return;
  }
  if (Exp == 0) {
    // Pseudo-denormal (bit 63 set) has effective exponent 1; true denormals shift left until bit 63 is set.
    if ((Sig & X87UnaryEdge::IntegerBit) != 0) {
      OutSig = Sig;
      OutExp = 1;
      return;
    }
    int32_t EffectiveExp = 1;
    while ((Sig & X87UnaryEdge::IntegerBit) == 0) {
      Sig <<= 1;
      --EffectiveExp;
    }
    OutSig = Sig;
    OutExp = EffectiveExp;
    return;
  }
  OutSig = Sig;
  OutExp = static_cast<int32_t>(Exp);
}

// Converts |f32| bits to normalized ext80 magnitude (zero, normal, subnormal, or inf).
inline void Float32AbsToExt80(uint32_t Bits, uint64_t& OutSig, int32_t& OutExp) noexcept {
  const uint32_t Exp = (Bits >> 23) & 0xffu;
  const uint32_t Mant = Bits & 0x007fffffu;
  if (Exp == 0) {
    if (Mant == 0) {
      OutSig = 0;
      OutExp = 0;
      return;
    }
    uint64_t Sig = uint64_t {Mant} << 40;
    int32_t EffectiveExp = 16257;
    while ((Sig & X87UnaryEdge::IntegerBit) == 0) {
      Sig <<= 1;
      --EffectiveExp;
    }
    OutSig = Sig;
    OutExp = EffectiveExp;
    return;
  }
  if (Exp == 0xffu) {
    OutSig = X87UnaryEdge::IntegerBit | (uint64_t {Mant} << 40);
    OutExp = static_cast<int32_t>(X87UnaryEdge::MaxExponent);
    return;
  }
  OutSig = X87UnaryEdge::IntegerBit | (uint64_t {Mant} << 40);
  OutExp = static_cast<int32_t>(Exp) + 16256;
}

// Converts |f64| bits to normalized ext80 magnitude (zero, normal, subnormal, or inf).
inline void Float64AbsToExt80(uint64_t Bits, uint64_t& OutSig, int32_t& OutExp) noexcept {
  const uint32_t Exp = static_cast<uint32_t>((Bits >> 52) & 0x7ffu);
  const uint64_t Mant = Bits & UINT64_C(0x000fffffffffffff);
  if (Exp == 0) {
    if (Mant == 0) {
      OutSig = 0;
      OutExp = 0;
      return;
    }
    uint64_t Sig = Mant << 11;
    int32_t EffectiveExp = 15361;
    while ((Sig & X87UnaryEdge::IntegerBit) == 0) {
      Sig <<= 1;
      --EffectiveExp;
    }
    OutSig = Sig;
    OutExp = EffectiveExp;
    return;
  }
  if (Exp == 0x7ffu) {
    OutSig = X87UnaryEdge::IntegerBit | (Mant << 11);
    OutExp = static_cast<int32_t>(X87UnaryEdge::MaxExponent);
    return;
  }
  OutSig = X87UnaryEdge::IntegerBit | (Mant << 11);
  OutExp = static_cast<int32_t>(Exp) + 15360;
}

inline bool IsExt80AbsGreater(uint64_t SigA, int32_t ExpA, uint64_t SigB, int32_t ExpB) noexcept {
  if (SigA == 0) {
    return false;
  }
  if (SigB == 0) {
    return true;
  }
  if (ExpA != ExpB) {
    return ExpA > ExpB;
  }
  return SigA > SigB;
}

// Commits sticky FSW flags, unmasked UM=0 exact-subnormal UE, ES/B, and Intel C1
// (1 iff rounded away from zero, i.e., |Result| > |Input|; 0 on exact/zero/inf/NaN/unmasked OE/UE)
// for FST/FSTP narrowing conversions to f32/f64.
inline void CommitFloatStoreStatus(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint64_t InputSig,
                                   uint16_t InputSignExp, uint8_t SoftFloatFlags, bool ResultIsSubnormal,
                                   uint64_t AbsResSig, int32_t AbsResExp) noexcept {
  using namespace FEXCore::X86State;
  uint8_t Flags = SoftFloatFlags;
  if ((FCW & 0x0010u) == 0 && ResultIsSubnormal && (Flags & (16u | 8u | 4u)) == 0) {
    Flags = static_cast<uint8_t>(Flags | 2u);
  }
  const bool Trapped = X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
  const bool UnmaskedOeUe = Trapped && (((Flags & 4u) != 0 && (FCW & 0x0008u) == 0) ||
                                        ((Flags & 2u) != 0 && (FCW & 0x0010u) == 0));
  uint8_t C1 = 0;
  const uint16_t InputExp = InputSignExp & X87UnaryEdge::MaxExponent;
  if (!UnmaskedOeUe && InputExp != X87UnaryEdge::MaxExponent && (Flags & 1u) != 0) {
    uint64_t AbsInSig = 0;
    int32_t AbsInExp = 0;
    NormalizeExt80Abs(InputSig, InputExp, AbsInSig, AbsInExp);
    C1 = IsExt80AbsGreater(AbsResSig, AbsResExp, AbsInSig, AbsInExp) ? 1u : 0u;
  }
  Frame->State.flags[X87FLAG_C1_LOC] = C1;
}

} // namespace FEXCore::CPU::X87IntegerEdge
