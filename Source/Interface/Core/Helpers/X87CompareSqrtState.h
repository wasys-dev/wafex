// SPDX-License-Identifier: MIT
#pragma once

#include "X87UnaryEdgeState.h"

namespace FEXCore::CPU::X87CompareSqrt {

inline constexpr uint64_t QuietBit = uint64_t {1} << 62;

enum class Ext80CompareClass { Ordered, Denormal, QuietNaN, SignalingNaN, Unsupported };

inline Ext80CompareClass ClassifyExt80Operand(uint64_t Significand, uint16_t SignExp) noexcept {
  const uint16_t Exponent = SignExp & X87UnaryEdge::MaxExponent;
  if (Exponent == 0) {
    // An exponent-zero value with the integer bit set is a pseudo-denormal.
    return Significand != 0 ? Ext80CompareClass::Denormal : Ext80CompareClass::Ordered;
  }
  if ((Significand & X87UnaryEdge::IntegerBit) == 0) {
    return Ext80CompareClass::Unsupported;
  }
  if (Exponent == X87UnaryEdge::MaxExponent && Significand != X87UnaryEdge::IntegerBit) {
    return (Significand & QuietBit) != 0 ? Ext80CompareClass::QuietNaN : Ext80CompareClass::SignalingNaN;
  }
  return Ext80CompareClass::Ordered;
}

inline uint16_t CanonicalizePseudoDenormalSignExp(uint64_t Significand, uint16_t SignExp) noexcept {
  if ((SignExp & X87UnaryEdge::MaxExponent) == 0 && (Significand & X87UnaryEdge::IntegerBit) != 0) {
    // x87 treats exponent-zero encodings with the integer bit set like the
    // corresponding exponent-one normal value for numeric comparison.
    return static_cast<uint16_t>((SignExp & X87UnaryEdge::SignBit) | 1u);
  }
  return SignExp;
}

inline bool CheckComparePreconditions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, bool Quiet,
                                      Ext80CompareClass LeftClass, Ext80CompareClass RightClass,
                                      bool& OutUnordered) noexcept {
  using namespace FEXCore::X86State;
  Frame->State.flags[X87FLAG_C1_LOC] = 0;
  const bool Unsupported = LeftClass == Ext80CompareClass::Unsupported || RightClass == Ext80CompareClass::Unsupported;
  const bool Signaling = LeftClass == Ext80CompareClass::SignalingNaN || RightClass == Ext80CompareClass::SignalingNaN;
  const bool QuietNaN = LeftClass == Ext80CompareClass::QuietNaN || RightClass == Ext80CompareClass::QuietNaN;
  if (Quiet && QuietNaN && !Signaling && !Unsupported) {
    OutUnordered = true;
    return true;
  }
  if (Unsupported || Signaling || (!Quiet && QuietNaN)) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
    }
    OutUnordered = true;
    return true;
  }
  OutUnordered = false;
  return false;
}

inline void RecordCompareDenormalIfOrdered(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, bool CompareResultUnordered,
                                           Ext80CompareClass LeftClass, Ext80CompareClass RightClass) noexcept {
  using namespace FEXCore::X86State;
  if (!CompareResultUnordered &&
      (LeftClass == Ext80CompareClass::Denormal || RightClass == Ext80CompareClass::Denormal)) {
    Frame->State.flags[X87FLAG_DE_LOC] = 1;
    if ((FCW & 0x0002) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
    }
  }
}

// Checks FSQRT operand preconditions:
// - Unsupported encoding or negative denormal -> IE (+ ES/B if IM unmasked; Indefinite if IM masked).
// - Positive denormal -> DE (+ ES/B and early abort if DM unmasked).
// Returns true if execution should stop before FSQRT.
inline bool CheckSqrtPreconditions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint64_t Significand,
                                   uint16_t SignExp, bool& OutReturnIndefinite) noexcept {
  using namespace FEXCore::X86State;
  OutReturnIndefinite = false;
  const bool Negative = (SignExp & X87UnaryEdge::SignBit) != 0;
  const Ext80CompareClass Class = ClassifyExt80Operand(Significand, SignExp);

  if (Class == Ext80CompareClass::Unsupported || (Negative && Class == Ext80CompareClass::Denormal)) {
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
    OutReturnIndefinite = true;
    return true;
  }

  if (!Negative && Class == Ext80CompareClass::Denormal) {
    Frame->State.flags[X87FLAG_DE_LOC] = 1;
    if ((FCW & 0x0002) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
      return true;
    }
  }

  return false;
}

// Signals ES/B for any unmasked SoftFloat exception after FSQRT.
// Returns true if an unmasked invalid exception occurred (caller preserves Source).
inline bool HandleSqrtPostExceptions(FEXCore::Core::CpuStateFrame* Frame, uint16_t FCW, uint8_t SoftFloatFlags) noexcept {
  X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, SoftFloatFlags);
  return (SoftFloatFlags & 16u) != 0 && (FCW & 0x0001) == 0;
}

} // namespace FEXCore::CPU::X87CompareSqrt
