// SPDX-License-Identifier: MIT
#pragma once
#ifndef WASM64_X87_STATUS_H_INCLUDED
#define WASM64_X87_STATUS_H_INCLUDED

#include <FEXCore/Core/X86Enums.h>

#include <cstdint>

namespace FEXCore::CPU {

// The other x87 status fields already have shared FEX save/restore paths.
inline constexpr unsigned WasmX87AdditionalStatusFlags[] {
  X86State::X87FLAG_DE_LOC, X86State::X87FLAG_ZE_LOC, X86State::X87FLAG_OE_LOC,
  X86State::X87FLAG_UE_LOC, X86State::X87FLAG_PE_LOC, X86State::X87FLAG_SF_LOC,
  X86State::X87FLAG_ES_LOC, X86State::X87FLAG_B_LOC,
};

inline uint16_t SaveWasmX87AdditionalStatus(const uint8_t* Flags) noexcept {
  unsigned Status = 0;
  for (unsigned Flag : WasmX87AdditionalStatusFlags) {
    Status |= (Flags[Flag] & 1u) << (Flag - X86State::X87FLAG_BASE);
  }
  return static_cast<uint16_t>(Status);
}

inline void RestoreWasmX87AdditionalStatus(uint8_t* Flags, uint16_t Status) noexcept {
  for (unsigned Flag : WasmX87AdditionalStatusFlags) {
    Flags[Flag] = (Status >> (Flag - X86State::X87FLAG_BASE)) & 1u;
  }
}

} // namespace FEXCore::CPU

#endif // WASM64_X87_STATUS_H_INCLUDED
