// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace Wafex::ColdIR {

// Private proof metadata, not part of the CIR3 wire format. Offsets are from
// the start of the serialized CIR3; widths are in bytes.
inline constexpr size_t kMaxCir3BodyRelocations = 16u;
struct Cir3BodyRelocation {
  uint16_t Offset = 0;
  uint8_t Width = 0;
};
struct Cir3BodyRelocations {
  uint8_t Count = 0;
  std::array<Cir3BodyRelocation, kMaxCir3BodyRelocations> Entries {};
};

} // namespace Wafex::ColdIR
