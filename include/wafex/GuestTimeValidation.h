// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <time.h>

namespace FEX::HLE {

[[nodiscard]] constexpr bool IsKnownValidClockId(std::int32_t Clock) noexcept {
  switch (Clock) {
  case CLOCK_REALTIME:
  case CLOCK_MONOTONIC:
  case CLOCK_PROCESS_CPUTIME_ID:
  case CLOCK_THREAD_CPUTIME_ID:
#ifdef CLOCK_MONOTONIC_RAW
  case CLOCK_MONOTONIC_RAW:
#endif
#ifdef CLOCK_REALTIME_COARSE
  case CLOCK_REALTIME_COARSE:
#endif
#ifdef CLOCK_MONOTONIC_COARSE
  case CLOCK_MONOTONIC_COARSE:
#endif
#ifdef CLOCK_BOOTTIME
  case CLOCK_BOOTTIME:
#endif
    return true;
  default: return false;
  }
}

[[nodiscard]] constexpr bool IsValidTimespecValues(std::int64_t Seconds, std::int64_t Nanoseconds) noexcept {
  return Seconds >= 0 && Nanoseconds >= 0 && Nanoseconds < 1'000'000'000;
}

} // namespace FEX::HLE
