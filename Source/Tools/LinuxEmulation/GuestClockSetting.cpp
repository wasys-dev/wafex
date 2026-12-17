// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestClockSetting.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/syscall.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::int64_t), "Wasm64 raw time syscalls require 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 guest-time ABI requires 64-bit pointers");

namespace {
struct KernelTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct KernelTimeval64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct KernelTimezone {
  std::int32_t MinutesWest;
  std::int32_t DstTime;
};

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct GuestTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

static_assert(sizeof(KernelTimespec64) == 16 && offsetof(KernelTimespec64, Seconds) == 0 && offsetof(KernelTimespec64, Nanoseconds) == 8,
              "x86-64 timespec ABI is two 64-bit words");
static_assert(sizeof(KernelTimeval64) == 16 && offsetof(KernelTimeval64, Seconds) == 0 && offsetof(KernelTimeval64, Microseconds) == 8,
              "x86-64 timeval ABI is two 64-bit words");
static_assert(sizeof(KernelTimezone) == 8 && offsetof(KernelTimezone, MinutesWest) == 0 && offsetof(KernelTimezone, DstTime) == 4, "timezon"
                                                                                                                                   "e ABI");
static_assert(sizeof(GuestTimespec32) == 8 && offsetof(GuestTimespec32, Seconds) == 0 && offsetof(GuestTimespec32, Nanoseconds) == 4,
              "i386 old_timespec32 ABI is two signed 32-bit words");
static_assert(sizeof(GuestTimeval32) == 8 && offsetof(GuestTimeval32, Seconds) == 0 && offsetof(GuestTimeval32, Microseconds) == 4,
              "i386 old_timeval32 ABI is two signed 32-bit words");
static_assert(sizeof(KernelTimespec64) == 16 && sizeof(KernelTimeval64) == 16);

constexpr long InvalidUserPointer = -1L;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

std::uint64_t SyscallResult(long Result) noexcept {
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}

long CopyInArgument(std::uint64_t GuestAddress, void* HostBuffer, std::size_t Size) noexcept {
  if (GuestAddress == 0) {
    return 0L;
  }
  if (GuestAddress > UINTPTR_MAX - Size ||
      Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) != 0) {
    // Keep a non-null invalid address for the raw syscall. This preserves the
    // kernel's validation order (for example, invalid clock IDs precede the
    // timespec copyin, and settimeofday validates timeval before timezone).
    return InvalidUserPointer;
  }
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(HostBuffer));
}

long CopyInTimespec32(std::uint64_t GuestAddress, KernelTimespec64& HostTimespec) noexcept {
  if (GuestAddress == 0) {
    return 0L;
  }

  GuestTimespec32 GuestTimespec {};
  if (GuestAddress > UINTPTR_MAX - sizeof(GuestTimespec) ||
      Wasm64CopyFromUser(&GuestTimespec, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), sizeof(GuestTimespec)) != 0) {
    return InvalidUserPointer;
  }

  HostTimespec.Seconds = GuestTimespec.Seconds;
  HostTimespec.Nanoseconds = GuestTimespec.Nanoseconds;
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostTimespec));
}

long CopyInTimeval32(std::uint64_t GuestAddress, KernelTimeval64& HostTimeval, bool& ValidUsec) noexcept {
  ValidUsec = true;
  if (GuestAddress == 0) {
    return 0L;
  }

  constexpr std::uint64_t FieldSize = sizeof(std::int32_t);
  if (GuestAddress > UINTPTR_MAX - 2 * FieldSize) {
    return InvalidUserPointer;
  }

  std::int32_t Seconds {};
  std::int32_t Microseconds {};
  const auto* GuestBytes = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(GuestAddress));
  if (Wasm64CopyFromUser(&Seconds, GuestBytes, sizeof(Seconds)) != 0 ||
      Wasm64CopyFromUser(&Microseconds, GuestBytes + FieldSize, sizeof(Microseconds)) != 0) {
    return InvalidUserPointer;
  }

  HostTimeval.Seconds = Seconds;
  HostTimeval.Microseconds = Microseconds;
  ValidUsec = Microseconds >= 0 && Microseconds < 1'000'000;
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostTimeval));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockSettime64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t GuestTimespec) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  KernelTimespec64 Timespec {};
  const long HostTimespec = CopyInArgument(GuestTimespec, &Timespec, sizeof(Timespec));
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_clock_settime), static_cast<long>(Clock), HostTimespec, 0L, 0L, 0L, 0L);
  return SyscallResult(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t GuestTimespec) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  KernelTimespec64 Timespec {};
  const long HostTimespec = CopyInTimespec32(GuestTimespec, Timespec);
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_clock_settime), static_cast<long>(Clock), HostTimespec, 0L, 0L, 0L, 0L);
  return SyscallResult(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSettimeofday64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimeval, std::uint64_t GuestTimezone) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  KernelTimeval64 Timeval {};
  KernelTimezone Timezone {};
  const long HostTimeval = CopyInArgument(GuestTimeval, &Timeval, sizeof(Timeval));
  const long HostTimezone = CopyInArgument(GuestTimezone, &Timezone, sizeof(Timezone));
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_settimeofday), HostTimeval, HostTimezone, 0L, 0L, 0L, 0L);
  return SyscallResult(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSettimeofday32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimeval, std::uint64_t GuestTimezone) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  KernelTimeval64 Timeval {};
  KernelTimezone Timezone {};
  bool ValidUsec {};
  const long HostTimeval = CopyInTimeval32(GuestTimeval, Timeval, ValidUsec);

  // Linux checks tv_usec before attempting to copy the timezone. Avoid even
  // reading that guest pointer when the time value already determines EFAULT
  // or EINVAL; the host syscall still supplies the final error result.
  long HostTimezone = 0L;
  if (HostTimeval != InvalidUserPointer && ValidUsec) {
    HostTimezone = CopyInArgument(GuestTimezone, &Timezone, sizeof(Timezone));
  }

  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_settimeofday), HostTimeval, HostTimezone, 0L, 0L, 0L, 0L);
  return SyscallResult(Result);
}
