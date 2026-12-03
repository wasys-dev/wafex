// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <poll.h>

namespace FEX::HLE {

inline constexpr std::size_t kGuestPollStackFDCount = 30;

using GuestPollHeapAlloc = std::unique_ptr<struct pollfd, decltype(&std::free)>;

[[nodiscard]] inline bool GuestPollRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  const std::uint64_t LastOffset = static_cast<std::uint64_t>(Size - 1);
  return Address <= std::numeric_limits<std::uint64_t>::max() - LastOffset;
}

[[nodiscard]] inline struct pollfd* SelectGuestPollBuffer(std::size_t Nfds, struct pollfd* StackBuffer, std::size_t StackCapacity,
                                                          GuestPollHeapAlloc& HeapBuffer) noexcept {
  if (Nfds <= StackCapacity) {
    return StackBuffer;
  }
  if (Nfds > std::numeric_limits<std::size_t>::max() / sizeof(struct pollfd)) {
    return nullptr;
  }
  HeapBuffer.reset(static_cast<struct pollfd*>(std::malloc(Nfds * sizeof(struct pollfd))));
  return HeapBuffer.get();
}

} // namespace FEX::HLE
