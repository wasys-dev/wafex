// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestTime.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/GuestTimeValidation.h"
#include "FEXWasm/UserMemory.h"

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/time.h>
#include <sys/times.h>
#include <time.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 guest-time ABI requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 time structs require 64-bit long");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "x86-64 time_t must be 64 bits");
static_assert(sizeof(clockid_t) == sizeof(std::int32_t), "x86-64 clockid_t must be 32 bits");

static_assert(sizeof(timespec) == 16 && offsetof(timespec, tv_sec) == 0 && offsetof(timespec, tv_nsec) == 8 &&
                sizeof(((timespec*)nullptr)->tv_sec) == 8 && sizeof(((timespec*)nullptr)->tv_nsec) == 8,
              "x86-64 timespec must contain two 64-bit fields");
static_assert(sizeof(timeval) == 16 && offsetof(timeval, tv_sec) == 0 && offsetof(timeval, tv_usec) == 8 &&
                sizeof(((timeval*)nullptr)->tv_sec) == 8 && sizeof(((timeval*)nullptr)->tv_usec) == 8,
              "x86-64 timeval must contain two 64-bit fields");
static_assert(sizeof(struct timezone) == 8 && offsetof(struct timezone, tz_minuteswest) == 0 && offsetof(struct timezone, tz_dsttime) == 4 &&
                sizeof(((struct timezone*)nullptr)->tz_minuteswest) == 4 && sizeof(((struct timezone*)nullptr)->tz_dsttime) == 4,
              "x86-64 timezone must contain two 32-bit fields");
static_assert(sizeof(struct tms) == 4 * sizeof(clock_t));
static_assert(sizeof(clock_t) == sizeof(std::int64_t));

namespace {
struct LinuxX86Timespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct LinuxX86Timeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct LinuxX86Timezone {
  std::int32_t MinutesWest;
  std::int32_t DstTime;
};

static_assert(sizeof(LinuxX86Timespec32) == 8);
static_assert(offsetof(LinuxX86Timespec32, Seconds) == 0);
static_assert(offsetof(LinuxX86Timespec32, Nanoseconds) == 4);
static_assert(sizeof(LinuxX86Timeval32) == 8);
static_assert(offsetof(LinuxX86Timeval32, Seconds) == 0);
static_assert(offsetof(LinuxX86Timeval32, Microseconds) == 4);
static_assert(sizeof(LinuxX86Timezone) == 8);
static_assert(offsetof(LinuxX86Timezone, MinutesWest) == 0);
static_assert(offsetof(LinuxX86Timezone, DstTime) == 4);

// Match Linux's x86 compat_tms wire layout without depending on LinuxSyscalls
// implementation headers from the shared HLE helper library.
struct LinuxX86Tms32 {
  std::int32_t User;
  std::int32_t System;
  std::int32_t ChildUser;
  std::int32_t ChildSystem;
};

static_assert(sizeof(LinuxX86Tms32) == 16);
static_assert(offsetof(LinuxX86Tms32, User) == 0);
static_assert(offsetof(LinuxX86Tms32, System) == 4);
static_assert(offsetof(LinuxX86Tms32, ChildUser) == 8);
static_assert(offsetof(LinuxX86Tms32, ChildSystem) == 12);

std::int32_t NarrowGuestClock(clock_t Value) noexcept {
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
}
} // namespace

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool GuestPointerFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

std::uint64_t CopyTimeStructToGuest(std::uint64_t Address, const void* Value, std::size_t Size) noexcept {
  if (!GuestPointerFits(Address, Size)) {
    return ErrorResult(EFAULT);
  }
  const int Error = FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Value, Size);
  return Error == 0 ? 0 : ErrorResult(Error);
}

void RefreshSharedMappingsForClock(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, const timespec& HostTime) noexcept {
  const timespec* MonotonicNow =
    (static_cast<clockid_t>(Clock) == CLOCK_MONOTONIC || static_cast<clockid_t>(Clock) == CLOCK_MONOTONIC_COARSE)
      ? &HostTime
      : nullptr;
  FEXWasmRefreshSmallSharedMappingsIfDueAt(Frame, 4'000'000ULL, MonotonicNow);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTime(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Output) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  time_t HostTime {};
  errno = 0;
  const time_t Result = ::time(&HostTime);
  if (Result == static_cast<time_t>(-1) && errno != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  if (Output != 0) {
    const std::uint64_t CopyResult = CopyTimeStructToGuest(Output, &HostTime, sizeof(HostTime));
    if (CopyResult != 0) {
      return CopyResult;
    }
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output) {
  if (Frame == nullptr || (Output == 0 && FEX::HLE::IsKnownValidClockId(Clock))) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  timespec HostTime {};
  if (::clock_gettime(static_cast<clockid_t>(Clock), &HostTime) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  RefreshSharedMappingsForClock(Frame, Clock, HostTime);
  return CopyTimeStructToGuest(Output, &HostTime, sizeof(HostTime));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGetres(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Always pass a valid host buffer so even a null guest output still follows
  // the host's clock-id validation path.
  timespec HostResolution {};
  if (::clock_getres(static_cast<clockid_t>(Clock), &HostResolution) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  if (Output == 0) {
    return 0;
  }
  return CopyTimeStructToGuest(Output, &HostResolution, sizeof(HostResolution));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGettimeofday(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Tv, std::uint64_t Timezone) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Tv == 0 && Timezone == 0) {
    return 0;
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Pass host-owned temporaries even when either guest output is null; some
  // libc implementations dereference these pointers unconditionally.
  timeval HostTime {};
  struct timezone HostTimezone {};
  if (::gettimeofday(&HostTime, &HostTimezone) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  FEXWasmRefreshSmallSharedMappingsIfDue(Frame, 4'000'000ULL);
  if (Tv != 0) {
    const std::uint64_t Result = CopyTimeStructToGuest(Tv, &HostTime, sizeof(HostTime));
    if (Result != 0) {
      return Result;
    }
  }
  if (Timezone != 0) {
    const std::uint64_t Result = CopyTimeStructToGuest(Timezone, &HostTimezone, sizeof(HostTimezone));
    if (Result != 0) {
      return Result;
    }
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTime32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Output) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  time_t HostTime {};
  errno = 0;
  const time_t Result = ::time(&HostTime);
  if (Result == static_cast<time_t>(-1) && errno != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }

  // The old i386 time ABI stores only the low 32 bits; Linux does not reject
  // a value merely because it is outside the signed 32-bit time range.
  const auto GuestTime = static_cast<std::int32_t>(HostTime);
  if (Output != 0) {
    const std::uint64_t CopyResult = CopyTimeStructToGuest(Output, &GuestTime, sizeof(GuestTime));
    if (CopyResult != 0) {
      return CopyResult;
    }
  }
  return static_cast<std::uint64_t>(GuestTime);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output) {
  if (Frame == nullptr || (Output == 0 && FEX::HLE::IsKnownValidClockId(Clock))) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  timespec HostTime {};
  if (::clock_gettime(static_cast<clockid_t>(Clock), &HostTime) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  RefreshSharedMappingsForClock(Frame, Clock, HostTime);

  // Match the legacy i386 timespec32 wire format by narrowing each field;
  // the old syscall does not add a separate overflow rejection.
  const LinuxX86Timespec32 GuestTime {static_cast<std::int32_t>(HostTime.tv_sec), static_cast<std::int32_t>(HostTime.tv_nsec)};
  return CopyTimeStructToGuest(Output, &GuestTime, sizeof(GuestTime));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGetres32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Keep a host-owned output buffer so clock-id validation still precedes a
  // null guest output, as it does for the native i386 route.
  timespec HostResolution {};
  if (::clock_getres(static_cast<clockid_t>(Clock), &HostResolution) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  if (Output == 0) {
    return 0;
  }

  const LinuxX86Timespec32 GuestResolution {static_cast<std::int32_t>(HostResolution.tv_sec), static_cast<std::int32_t>(HostResolution.tv_nsec)};
  return CopyTimeStructToGuest(Output, &GuestResolution, sizeof(GuestResolution));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGettimeofday32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Tv, std::uint64_t Timezone) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Tv == 0 && Timezone == 0) {
    return 0;
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  timeval HostTime {};
  struct timezone HostTimezone {};
  if (::gettimeofday(&HostTime, &HostTimezone) != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  FEXWasmRefreshSmallSharedMappingsIfDue(Frame, 4'000'000ULL);

  if (Tv != 0) {
    const LinuxX86Timeval32 GuestTime {static_cast<std::int32_t>(HostTime.tv_sec), static_cast<std::int32_t>(HostTime.tv_usec)};
    const std::uint64_t CopyResult = CopyTimeStructToGuest(Tv, &GuestTime, sizeof(GuestTime));
    if (CopyResult != 0) {
      return CopyResult;
    }
  }
  if (Timezone != 0) {
    const LinuxX86Timezone GuestTimezone {static_cast<std::int32_t>(HostTimezone.tz_minuteswest),
                                          static_cast<std::int32_t>(HostTimezone.tz_dsttime)};
    const std::uint64_t CopyResult = CopyTimeStructToGuest(Timezone, &GuestTimezone, sizeof(GuestTimezone));
    if (CopyResult != 0) {
      return CopyResult;
    }
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTimes32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTms) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct tms HostTms {};
  struct tms* HostTmsPointer = GuestTms == 0 ? nullptr : &HostTms;
  errno = 0;
  const clock_t HostResult = ::times(HostTmsPointer);
  if (HostResult == static_cast<clock_t>(-1) && errno != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }

  if (GuestTms != 0) {
    const LinuxX86Tms32 GuestValue {NarrowGuestClock(HostTms.tms_utime), NarrowGuestClock(HostTms.tms_stime),
                                    NarrowGuestClock(HostTms.tms_cutime), NarrowGuestClock(HostTms.tms_cstime)};
    const std::uint64_t CopyResult = CopyTimeStructToGuest(GuestTms, &GuestValue, sizeof(GuestValue));
    if (CopyResult != 0) {
      return CopyResult;
    }
  }

  // Linux compat_sys_times narrows both tms clock values and the return value
  // to the 32-bit guest clock_t width without range validation.
  const std::int32_t GuestResult = NarrowGuestClock(HostResult);
  return static_cast<std::uint64_t>(GuestResult);
}
