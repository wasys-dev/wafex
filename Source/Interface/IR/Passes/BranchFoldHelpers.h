// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {

// Returns the bit index [0, Width) when Mask (truncated to Width) has exactly
// one set bit, or std::nullopt for zero, multi-bit, or upper-only masks.
// CondClass::TSTZ/TSTNZ in BranchOps.cpp expects a bit index inline constant,
// not a raw bitmask.
inline std::optional<uint64_t> MatchSingleBitIndex(uint64_t Mask, bool Is32Bit) {
  const uint64_t WidthMask = Is32Bit ? 0xFFFFFFFFULL : ~0ULL;
  const uint64_t MaskedVal = Mask & WidthMask;
  if (!std::has_single_bit(MaskedVal)) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(std::countr_zero(MaskedVal));
}

struct AndZeroBitTestMatch {
  bool ValueIsSrc2 {false};
  uint64_t BitIndex {0};
};

// Matches (Val & SingleBitMask) or (SingleBitMask & Val) for folding
// OP_AND + OP_CONDJUMP(EQ/NEQ, 0) into TSTZ/TSTNZ.
inline std::optional<AndZeroBitTestMatch> MatchAndZeroSingleBit(
    bool Is32Bit,
    bool Src1IsConst, uint64_t Src1Val,
    bool Src2IsConst, uint64_t Src2Val) {
  if (Src2IsConst) {
    if (const auto Bit = MatchSingleBitIndex(Src2Val, Is32Bit)) {
      return AndZeroBitTestMatch {false, *Bit};
    }
  }
  if (Src1IsConst) {
    if (const auto Bit = MatchSingleBitIndex(Src1Val, Is32Bit)) {
      return AndZeroBitTestMatch {true, *Bit};
    }
  }
  return std::nullopt;
}

// Rewrites an (OP_AND == 0 / != 0) CondJump to TSTZ/TSTNZ via SSA-safe
// ReplaceArg0 / ReplaceArg1 callbacks so caller maintains exact use counts.
template <typename ReplaceArg0Fn, typename ReplaceArg1Fn, typename SetCondFn, typename MarkDeadFn>
bool TryFoldAndZeroBitTest(
    bool IsEq,
    bool Is32Bit,
    bool Src1IsConst, uint64_t Src1Val,
    bool Src2IsConst, uint64_t Src2Val,
    ReplaceArg0Fn&& ReplaceArg0,
    ReplaceArg1Fn&& ReplaceArg1,
    SetCondFn&& SetCond,
    MarkDeadFn&& MarkDead) {
  const auto Match = MatchAndZeroSingleBit(Is32Bit, Src1IsConst, Src1Val, Src2IsConst, Src2Val);
  if (!Match.has_value()) {
    return false;
  }
  ReplaceArg0(Match->ValueIsSrc2);
  ReplaceArg1(Match->BitIndex);
  SetCond(IsEq);
  MarkDead();
  return true;
}

} // namespace FEXCore::CPU::Wasm64
