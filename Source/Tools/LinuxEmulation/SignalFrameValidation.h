// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEX::HLE {

struct SignalFrameRegion {
  std::size_t Offset;
  std::size_t Size;
};

// Overflow-safe half-open interval overlap check for [Offset, Offset + Size).
[[nodiscard]] constexpr bool SignalFrameRangesOverlap(SignalFrameRegion A, SignalFrameRegion B) noexcept {
  if (A.Size == 0 || B.Size == 0) {
    return false;
  }
  if (A.Offset >= B.Offset) {
    return (A.Offset - B.Offset) < B.Size;
  }
  return (B.Offset - A.Offset) < A.Size;
}

[[nodiscard]] constexpr bool ValidateSignalFrame64RegionsDisjoint(std::size_t RestorerOffset,
                                                                    std::size_t UContextOffset, std::size_t UContextSize,
                                                                    std::size_t SigInfoOffset, std::size_t SigInfoSize,
                                                                    std::size_t FPStateOffset, std::size_t FPStateSize,
                                                                    std::size_t HostStackOffset) noexcept {
  const std::array<SignalFrameRegion, 5> Regions {{
    {.Offset = RestorerOffset, .Size = sizeof(std::uint64_t)},
    {.Offset = UContextOffset, .Size = UContextSize},
    {.Offset = SigInfoOffset, .Size = SigInfoSize},
    {.Offset = FPStateOffset, .Size = FPStateSize},
    {.Offset = HostStackOffset, .Size = sizeof(std::uint64_t)},
  }};
  for (std::size_t I = 0; I < Regions.size(); ++I) {
    for (std::size_t J = I + 1; J < Regions.size(); ++J) {
      if (SignalFrameRangesOverlap(Regions[I], Regions[J])) {
        return false;
      }
    }
  }
  return true;
}

} // namespace FEX::HLE
