// SPDX-License-Identifier: MIT
#pragma once

#include "X87UnaryEdgeState.h"

namespace FEXCore::CPU::X87BinaryEdge {

// Checks x87 basic arithmetic (FADD/FSUB/FMUL/FDIV) operand preconditions:
// 1. Unsupported encoding -> IE (+ ES/B if IM unmasked; Indefinite if IM masked).
// 2. Ordered denormal operand (unless FDIV-by-zero precedence) -> DE (+ ES/B if DM unmasked).
// Returns true if execution should stop before the arithmetic operation.
inline bool CheckBinaryArithmeticPreconditions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, bool LeftUnsupported,
                                               bool RightUnsupported, bool LeftDenormal, bool RightDenormal,
                                               bool LeftOrdered, bool RightOrdered, bool DivideByZeroPrecedence,
                                               bool& OutReturnIndefinite) noexcept {
  using namespace FEXCore::X86State;
  OutReturnIndefinite = false;
  Frame->State.flags[X87FLAG_C1_LOC] = 0;
  if (LeftUnsupported || RightUnsupported) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
    OutReturnIndefinite = true;
    return true;
  }

  if (!DivideByZeroPrecedence && (LeftDenormal || RightDenormal) && LeftOrdered && RightOrdered) {
    Frame->State.flags[X87FLAG_DE_LOC] = 1;
    if ((FCW & 0x0002) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
  }
  return false;
}

// Normalizes a finite nonzero ext80 magnitude (handles normal, pseudo-denormal, and denormal).
inline void NormalizeExt80Mag(uint64_t Sig, uint16_t Exp, uint64_t& OutSig, int32_t& OutExp) noexcept {
  Exp &= X87UnaryEdge::MaxExponent;
  if (Exp == 0) {
    if ((Sig & X87UnaryEdge::IntegerBit) != 0) {
      OutSig = Sig;
      OutExp = 1;
      return;
    }
    int32_t EffExp = 1;
    while ((Sig & X87UnaryEdge::IntegerBit) == 0) {
      Sig <<= 1;
      --EffExp;
    }
    OutSig = Sig;
    OutExp = EffExp;
    return;
  }
  OutSig = Sig;
  OutExp = static_cast<int32_t>(Exp);
}

// Exact signed comparison of |Z| vs (|X| + |Y|) for normalized nonzero magnitudes.
// Returns +1 if |Z| > |X| + |Y|, -1 if |Z| < |X| + |Y|, 0 if equal.
inline int CompareMagVsSum(uint64_t MX, int32_t EX, uint64_t MY, int32_t EY, uint64_t MZ, int32_t EZ) noexcept {
  if (EX < EY || (EX == EY && MX < MY)) {
    const uint64_t TM = MX; MX = MY; MY = TM;
    const int32_t TE = EX; EX = EY; EY = TE;
  }
  if (EZ < EX || (EZ == EX && MZ <= MX)) {
    return -1;
  }
  if (EZ > EX + 1) {
    return 1;
  }
  const unsigned __int128 SX = static_cast<unsigned __int128>(MX);
  const unsigned __int128 SZ = static_cast<unsigned __int128>(MZ) << (EZ - EX);
  const unsigned __int128 Diff = SZ - SX; // Strictly positive, fits in 65 bits.
  uint64_t DM = 0;
  int32_t DE = EX;
  uint64_t RemBit = 0;
  if ((Diff >> 64) != 0) {
    DM = static_cast<uint64_t>(Diff >> 1);
    RemBit = static_cast<uint64_t>(Diff & 1u);
    DE = EX + 1;
  } else {
    DM = static_cast<uint64_t>(Diff);
    const int Shift = __builtin_clzll(DM);
    DM <<= Shift;
    DE = EX - Shift;
  }
  if (DE != EY) {
    return DE > EY ? 1 : -1;
  }
  if (DM != MY) {
    return DM > MY ? 1 : -1;
  }
  return RemBit != 0 ? 1 : 0;
}

// Computes exact Intel x87 C1 (round-up-in-magnitude bit) for basic binary ops
// (OpKind: 0=Add, 1=Sub, 2=Mul, 3=Div) across all PC=24/53/64 and RC=0..3.
inline uint8_t ComputeBinaryArithmeticC1(uint8_t OpKind, uint64_t SigA, uint16_t SeA,
                                         uint64_t SigB, uint16_t SeB,
                                         uint64_t SigR, uint16_t SeR,
                                         uint16_t FCW, uint8_t Flags, bool Trapped) noexcept {
  const bool UnmaskedOeUe = Trapped && (((Flags & 4u) != 0 && (FCW & 0x0008u) == 0) ||
                                        ((Flags & 2u) != 0 && (FCW & 0x0010u) == 0));
  if (UnmaskedOeUe || (Flags & (16u | 8u)) != 0 || (Flags & 1u) == 0) {
    return 0;
  }
  const uint16_t ExpA = SeA & X87UnaryEdge::MaxExponent;
  const uint16_t ExpB = SeB & X87UnaryEdge::MaxExponent;
  const uint16_t ExpR = SeR & X87UnaryEdge::MaxExponent;
  if (ExpA == X87UnaryEdge::MaxExponent || ExpB == X87UnaryEdge::MaxExponent) {
    return 0;
  }
  if (ExpR == X87UnaryEdge::MaxExponent) {
    // Masked overflow to +/-Inf always sets C1=1; NaN clears C1=0.
    return SigR == X87UnaryEdge::IntegerBit ? 1u : 0u;
  }
  if (SigR == 0) {
    return 0;
  }
  uint64_t MR = 0;
  int32_t ER = 0;
  NormalizeExt80Mag(SigR, ExpR, MR, ER);

  if (OpKind <= 1 && (SigA == 0 || SigB == 0)) {
    // Add/Sub with zero operand still rounds the nonzero operand under PC=24/53.
    const uint64_t NZSig = SigA == 0 ? SigB : SigA;
    const uint16_t NZExp = SigA == 0 ? ExpB : ExpA;
    if (NZSig == 0) {
      return 0;
    }
    uint64_t MN = 0;
    int32_t EN = 0;
    NormalizeExt80Mag(NZSig, NZExp, MN, EN);
    if (ER != EN) {
      return ER > EN ? 1u : 0u;
    }
    return MR > MN ? 1u : 0u;
  }
  if (SigA == 0 || SigB == 0) {
    return 0;
  }
  uint64_t MA = 0, MB = 0;
  int32_t EA = 0, EB = 0;
  NormalizeExt80Mag(SigA, ExpA, MA, EA);
  NormalizeExt80Mag(SigB, ExpB, MB, EB);

  if (OpKind == 2) {
    // Multiply: compare |R| vs |A| * |B| exactly.
    const unsigned __int128 Prod = static_cast<unsigned __int128>(MA) * static_cast<unsigned __int128>(MB);
    uint64_t Hi = static_cast<uint64_t>(Prod >> 64);
    const uint64_t Lo = static_cast<uint64_t>(Prod);
    int32_t EP = EA + EB - 16383;
    if ((Hi & X87UnaryEdge::IntegerBit) != 0) {
      ++EP;
    } else {
      Hi = (Hi << 1) | (Lo >> 63);
    }
    if (ER != EP) {
      return ER > EP ? 1u : 0u;
    }
    return MR > Hi ? 1u : 0u;
  }
  if (OpKind == 3) {
    // Divide: |R| > |A| / |B| iff |R| * |B| > |A|.
    const unsigned __int128 Prod = static_cast<unsigned __int128>(MR) * static_cast<unsigned __int128>(MB);
    uint64_t Hi = static_cast<uint64_t>(Prod >> 64);
    uint64_t Lo = static_cast<uint64_t>(Prod);
    int32_t EP = ER + EB - 16383;
    if ((Hi & X87UnaryEdge::IntegerBit) != 0) {
      ++EP;
    } else {
      Hi = (Hi << 1) | (Lo >> 63);
      Lo <<= 1;
    }
    if (EP != EA) {
      return EP > EA ? 1u : 0u;
    }
    if (Hi != MA) {
      return Hi > MA ? 1u : 0u;
    }
    return Lo != 0 ? 1u : 0u;
  }
  // Add (0) or Sub (1).
  const uint16_t SignA = SeA & X87UnaryEdge::SignBit;
  const uint16_t SignB = (SeB ^ (OpKind == 1 ? X87UnaryEdge::SignBit : 0)) & X87UnaryEdge::SignBit;
  if (SignA == SignB) {
    return CompareMagVsSum(MA, EA, MB, EB, MR, ER) > 0 ? 1u : 0u;
  }
  // Opposite signs: ensure |A| >= |B|, then |R| > |A| - |B| iff |R| + |B| > |A|.
  if (EA < EB || (EA == EB && MA < MB)) {
    const uint64_t TM = MA; MA = MB; MB = TM;
    const int32_t TE = EA; EA = EB; EB = TE;
  }
  return CompareMagVsSum(MR, ER, MB, EB, MA, EA) < 0 ? 1u : 0u;
}

} // namespace FEXCore::CPU::X87BinaryEdge
