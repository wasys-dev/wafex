// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEX::HLE {

[[nodiscard]] constexpr bool IsValidDeferredSignalNumber(int Signal) noexcept {
  return Signal >= 1 && Signal <= 64;
}

[[nodiscard]] constexpr std::uint64_t DeferredSignalMaskBit(int Signal) noexcept {
  return IsValidDeferredSignalNumber(Signal) ? (std::uint64_t {1} << (Signal - 1)) : 0;
}

template<typename DeferredContainer>
[[nodiscard]] bool HasDeferredSignal(const DeferredContainer& Deferred, int Signal) noexcept {
  for (const auto& Entry : Deferred) {
    if (Entry.Signal == Signal) {
      return true;
    }
  }
  return false;
}

// Selects the oldest unblocked deferred signal (FIFO order) so queued real-time
// and distinct async signals drain in arrival order. Returns Deferred.size()
// when no queued signal is currently unblocked.
template<typename DeferredContainer>
[[nodiscard]] std::size_t SelectNextUnblockedDeferredSignal(const DeferredContainer& Deferred,
                                                            std::uint64_t BlockedMask) noexcept {
  for (std::size_t Index = 0; Index < Deferred.size(); ++Index) {
    const auto& Candidate = Deferred[Index];
    const std::uint64_t CandidateBit = DeferredSignalMaskBit(Candidate.Signal);
    if (CandidateBit != 0 && (BlockedMask & CandidateBit) == 0) {
      return Index;
    }
  }
  return Deferred.size();
}

// A pending bit may be cleared only when the signal is unblocked and no other
// deferred instance of the same signal remains queued.
template<typename DeferredContainer>
[[nodiscard]] bool ShouldClearPendingSignalBit(const DeferredContainer& Deferred, int Signal,
                                               std::uint64_t BlockedMask) noexcept {
  const std::uint64_t Bit = DeferredSignalMaskBit(Signal);
  if (Bit == 0 || (BlockedMask & Bit) != 0) {
    return false;
  }
  return !HasDeferredSignal(Deferred, Signal);
}

} // namespace FEX::HLE
