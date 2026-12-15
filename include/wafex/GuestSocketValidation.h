// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unistd.h>

namespace FEX::HLE {

inline constexpr std::uint64_t kGuestSocketPageSize = 4096;
inline constexpr std::uint64_t kGuestSocketMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(kGuestSocketPageSize - 1);
inline constexpr std::uint64_t kGuestSocketMaxSSIZE = static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max());
inline constexpr std::size_t kGuestSockaddrStorageSize = 128;

[[nodiscard]] constexpr bool IsValidGuestSockaddrLength(std::uint32_t RawLength) noexcept {
  const std::int32_t SignedLength = std::bit_cast<std::int32_t>(RawLength);
  return SignedLength >= 0 && static_cast<std::uint32_t>(SignedLength) <= kGuestSockaddrStorageSize;
}

[[nodiscard]] constexpr bool ClampGuestSocketIOAmount(std::uint64_t Length, std::size_t& Amount) noexcept {
  if (Length > kGuestSocketMaxSSIZE) {
    return false;
  }
  Amount = static_cast<std::size_t>(Length > kGuestSocketMaxRWCount ? kGuestSocketMaxRWCount : Length);
  return true;
}

} // namespace FEX::HLE
