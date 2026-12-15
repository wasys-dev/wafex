// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU::Wasm64::X87ControlWord {
inline constexpr uint16_t WritableMask = 0x1F3F;
inline constexpr uint16_t RequiredOneBits = 0x0040;

[[nodiscard]] constexpr uint16_t Normalize(uint16_t Value) noexcept {
  return (Value & WritableMask) | RequiredOneBits;
}
} // namespace FEXCore::CPU::Wasm64::X87ControlWord
