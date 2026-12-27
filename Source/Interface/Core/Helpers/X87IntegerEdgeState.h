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

  Frame->State.flags[X87FLAG_C1_LOC] = Result.C1 ? 1 : 0;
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
    Frame->State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      Frame->State.flags[X87FLAG_ES_LOC] = 1;
      Frame->State.flags[X87FLAG_B_LOC] = 1;
    }
    return true;
  }
  return false;
}

} // namespace FEXCore::CPU::X87IntegerEdge
