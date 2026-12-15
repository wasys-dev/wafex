// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace FEX::HLE {

inline constexpr std::uint32_t kGuestIOVectorMax = IOV_MAX;

[[nodiscard]] constexpr bool IsNumericallyValidGuestIOVectorRange(std::uint64_t Base, std::uint64_t Length,
                                                                  std::uint32_t GuestWordBits) noexcept {
  if (GuestWordBits == 32) {
    constexpr std::uint64_t GuestAddressSpaceSize = std::uint64_t {1} << 32;
    return Base < GuestAddressSpaceSize && Length <= GuestAddressSpaceSize - Base;
  }
  return Length <= std::numeric_limits<std::uint64_t>::max() - Base;
}

[[nodiscard]] constexpr int ValidateGuestVectorIOArgs(std::uint32_t GuestWordBits, std::uint32_t Count, bool IsPositioned,
                                                      std::int64_t Offset, bool IsV2, std::uint64_t GuestIov) noexcept {
  if (GuestWordBits != 32 && GuestWordBits != 64) {
    return EINVAL;
  }
  if (Count > kGuestIOVectorMax) {
    return EINVAL;
  }
  if (IsPositioned && Offset < 0 && !(IsV2 && Offset == -1)) {
    return EINVAL;
  }
  if (Count == 0) {
    return 0;
  }

  const std::uint64_t DescriptorAddress = GuestWordBits == 32 ? static_cast<std::uint32_t>(GuestIov) : GuestIov;
  const std::uint64_t DescriptorBytes = static_cast<std::uint64_t>(Count) * (GuestWordBits == 32 ? 8u : 16u);
  if (DescriptorAddress == 0 || DescriptorAddress > std::numeric_limits<std::uintptr_t>::max() ||
      !IsNumericallyValidGuestIOVectorRange(DescriptorAddress, DescriptorBytes, GuestWordBits)) {
    return EFAULT;
  }
  return 0;
}

} // namespace FEX::HLE
