// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace FEX::HLE {

inline constexpr int kGuestFDKindCacheSize = 256;

enum class GuestFDKind : std::uint8_t {
  Unknown = 0,
  NonRegular = 1,
  Regular = 2,
};

inline std::array<std::atomic<std::uint8_t>, kGuestFDKindCacheSize>& GetGuestFDKindCache() noexcept {
  static std::array<std::atomic<std::uint8_t>, kGuestFDKindCacheSize> Cache {};
  return Cache;
}

inline GuestFDKind WafexGetCachedGuestFDKind(int FD) noexcept {
  if (FD < 0 || FD >= kGuestFDKindCacheSize) {
    return GuestFDKind::Unknown;
  }
  return static_cast<GuestFDKind>(GetGuestFDKindCache()[static_cast<std::size_t>(FD)].load(std::memory_order_relaxed));
}

inline void WafexSetCachedGuestFDKind(int FD, GuestFDKind Kind) noexcept {
  if (FD < 0 || FD >= kGuestFDKindCacheSize) {
    return;
  }
  GetGuestFDKindCache()[static_cast<std::size_t>(FD)].store(static_cast<std::uint8_t>(Kind), std::memory_order_relaxed);
}

inline void WafexInvalidateGuestFDKind(int FD) noexcept {
  WafexSetCachedGuestFDKind(FD, GuestFDKind::Unknown);
}

inline void WafexInvalidateGuestFDKindRange(unsigned int First, unsigned int Last) noexcept {
  if (First >= static_cast<unsigned int>(kGuestFDKindCacheSize) || First > Last) {
    return;
  }
  const unsigned int End =
    Last >= static_cast<unsigned int>(kGuestFDKindCacheSize) ? static_cast<unsigned int>(kGuestFDKindCacheSize - 1) : Last;
  auto& Cache = GetGuestFDKindCache();
  for (unsigned int FD = First; FD <= End; ++FD) {
    Cache[static_cast<std::size_t>(FD)].store(static_cast<std::uint8_t>(GuestFDKind::Unknown), std::memory_order_relaxed);
  }
}

inline void WafexResetGuestFDKindCache() noexcept {
  auto& Cache = GetGuestFDKindCache();
  for (auto& Entry : Cache) {
    Entry.store(static_cast<std::uint8_t>(GuestFDKind::Unknown), std::memory_order_relaxed);
  }
}

} // namespace FEX::HLE
