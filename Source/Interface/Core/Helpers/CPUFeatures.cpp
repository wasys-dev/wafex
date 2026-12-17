// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/CPUFeatures.h"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <time.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm CPU feature bridge requires 64-bit pointers");
static_assert(sizeof(WafexCPUIDVector) == 16, "CPUID bridge result must match a Wasm v128");

namespace {
FEXCore::Context::Context* GetContext(FEXCore::Core::CpuStateFrame* Frame, const char* Operation) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("{} called without a CPU state frame", Operation);
  }
  if (Frame->Thread == nullptr) {
    ERROR_AND_DIE_FMT("{} called without an internal thread state", Operation);
  }
  FEXCore::Context::Context* Context = Frame->Thread->CTX;
  if (Context == nullptr) {
    ERROR_AND_DIE_FMT("{} called without a context", Operation);
  }
  return Context;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WafexCPUIDVector WafexCPUID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function,
                                                                    std::uint64_t Leaf) {
  const auto Results = GetContext(Frame, "Wasm CPUID bridge")
                         ->RunCPUIDFunction(static_cast<std::uint32_t>(Function), static_cast<std::uint32_t>(Leaf));
  return WafexCPUIDVector {Results.eax, Results.ebx, Results.ecx, Results.edx};
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexXGetBV(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function) {
  const auto Results = GetContext(Frame, "Wasm XGetBV bridge")->RunXCRFunction(static_cast<std::uint32_t>(Function));
  return (static_cast<std::uint64_t>(Results.edx) << 32) | Results.eax;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexCycleCounter(FEXCore::Core::CpuStateFrame* Frame) {
  static_cast<void>(GetContext(Frame, "Wasm cycle-counter bridge"));

  timespec Time {};
  errno = 0;
  if (clock_gettime(CLOCK_MONOTONIC, &Time) != 0) {
    const int Error = errno;
    ERROR_AND_DIE_FMT("clock_gettime(CLOCK_MONOTONIC) failed: errno={} ({})", Error, std::strerror(Error));
  }
  if (Time.tv_sec < 0 || Time.tv_nsec < 0 || Time.tv_nsec >= 1'000'000'000) {
    ERROR_AND_DIE_FMT("clock_gettime(CLOCK_MONOTONIC) returned invalid timespec ({}, {})", Time.tv_sec, Time.tv_nsec);
  }

  constexpr std::uint64_t NanosecondsPerSecond = 1'000'000'000;
  const auto Seconds = static_cast<std::uint64_t>(Time.tv_sec);
  const auto Nanoseconds = static_cast<std::uint64_t>(Time.tv_nsec);
  if (Seconds > (std::numeric_limits<std::uint64_t>::max() - Nanoseconds) / NanosecondsPerSecond) {
    ERROR_AND_DIE_FMT("CLOCK_MONOTONIC nanosecond count overflows uint64_t");
  }
  return Seconds * NanosecondsPerSecond + Nanoseconds;
}
