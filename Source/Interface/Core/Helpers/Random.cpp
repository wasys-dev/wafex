// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/Random.h"

#include <cstdint>

#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING)
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING)
static_assert(sizeof(void*) == 8 && sizeof(void*) == sizeof(long), "Wasm random bridge requires a 64-bit Linux host");
#endif

extern "C" FEX_DEFAULT_VISIBILITY WafexRandomVector WafexRandom(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Reseed) {
  // Reseed requests the hardware reseed instruction on native hosts. Both
  // forms use the Linux kernel RNG here; getrandom is a compatibility fallback,
  // not an emulation of the hardware entropy source.
  static_cast<void>(Frame);
  static_cast<void>(Reseed);

#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING) && defined(SYS_getrandom)
  std::uint64_t Value {};
  const long Result = ::syscall(static_cast<long>(SYS_getrandom), static_cast<long>(reinterpret_cast<std::intptr_t>(&Value)),
                                static_cast<long>(sizeof(Value)), static_cast<long>(GRND_NONBLOCK), 0L, 0L, 0L);
  if (Result == static_cast<long>(sizeof(Value))) {
    return WafexRandomVector {Value, 1};
  }
#endif

  // RDRAND reports an invalid result when the host fallback cannot supply a
  // complete machine word. Do not expose partially written data as valid.
  return WafexRandomVector {0, 0};
}
