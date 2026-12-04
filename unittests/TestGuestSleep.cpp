// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/GuestSleep.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <time.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

static std::uint64_t RefreshCalls = 0;

void FEXWasmRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t /*MinIntervalNs*/) noexcept {
  // Simulate internal clock_gettime/fstat/pread clobbering errno after nanosleep.
  ++RefreshCalls;
  errno = EBADF;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // Invalid tv_nsec causes host nanosleep()/clock_nanosleep() to fail with EINVAL;
  // post-sleep shared-mapping refresh must be skipped on non-EINTR errors.
  timespec InvalidReq {.tv_sec = 0, .tv_nsec = 1'000'000'000L};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));

  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } InvalidReq32 {.Seconds = 0, .Nanoseconds = 1'000'000'000};
  assert(FEXWasmGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 0);

  // Valid zero-length sleep succeeds cleanly and triggers post-sleep refresh.
  timespec ZeroReq {.tv_sec = 0, .tv_nsec = 0};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(RefreshCalls == 2);

  return 0;
}
