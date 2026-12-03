// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cerrno>
#include <cstdint>

namespace FEX::HLE {

inline constexpr std::int64_t kGuestFutexNanosecondsPerSecond = 1'000'000'000;

[[nodiscard]] constexpr int ValidateGuestFutexAddress(std::uint64_t GuestAddress, std::uint64_t TaskMax) noexcept {
  if ((GuestAddress & (alignof(std::uint32_t) - 1)) != 0) {
    return EINVAL;
  }
  if (GuestAddress > TaskMax || sizeof(std::uint32_t) > TaskMax - GuestAddress) {
    return EFAULT;
  }
  return 0;
}

[[nodiscard]] constexpr bool IsValidGuestFutexTimespec(std::int64_t Seconds, std::int64_t Nanoseconds) noexcept {
  return Seconds >= 0 && Nanoseconds >= 0 && Nanoseconds < kGuestFutexNanosecondsPerSecond;
}

[[nodiscard]] constexpr int ValidateGuestFutexRequeueCounts(std::uint32_t WakeCountRaw, std::uint64_t RequeueCountRaw) noexcept {
  const std::int32_t WakeCount = std::bit_cast<std::int32_t>(WakeCountRaw);
  const std::int32_t RequeueCount = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(RequeueCountRaw));
  if (WakeCount < 0 || RequeueCount < 0) {
    return EINVAL;
  }
  return 0;
}

} // namespace FEX::HLE
