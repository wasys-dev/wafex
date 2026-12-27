// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
inline constexpr uint32_t FPControlValid = 0x80000000U;
// Get/SetRoundingMode carry the two RC bits and FTZ in their low three bits.
inline constexpr uint32_t FPControlRoundingMask = 7;
inline constexpr uint32_t FPControlDAZ = 8;

inline uint32_t FPControlFromMXCSR(uint32_t MXCSR) {
  return FPControlValid | ((MXCSR >> 13) & FPControlRoundingMask) | ((MXCSR >> 3) & FPControlDAZ);
}

inline uint32_t RestoreExecutionFPControl(uint32_t SavedControl, const Core::CPUState& SavedState, const Core::CPUState& RestoredState) {
  if ((RestoredState.mxcsr & 0xe040U) != (SavedState.mxcsr & 0xe040U)) {
    return FPControlFromMXCSR(RestoredState.mxcsr);
  }
  constexpr uint16_t FCWRoundingMask = 0x0c00U;
  constexpr uint32_t FPControlRCMask = 0x3U;
  if ((RestoredState.FCW & FCWRoundingMask) != (SavedState.FCW & FCWRoundingMask)) {
    const uint32_t Control = (SavedControl & FPControlValid) ? SavedControl : FPControlFromMXCSR(SavedState.mxcsr);
    return (Control & ~FPControlRCMask) | ((RestoredState.FCW >> 10) & FPControlRCMask);
  }
  return SavedControl;
}
} // namespace FEXCore::CPU::Wasm64
