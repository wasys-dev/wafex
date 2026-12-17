// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSleep.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <time.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 guest sleep ABI requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 timespec requires 64-bit long");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "x86-64 time_t must be 64 bits");
static_assert(sizeof(timespec) == 16 && offsetof(timespec, tv_sec) == 0 && offsetof(timespec, tv_nsec) == 8 &&
                sizeof(((timespec*)nullptr)->tv_sec) == 8 && sizeof(((timespec*)nullptr)->tv_nsec) == 8,
              "x86-64 timespec must contain two 64-bit fields");

namespace {
struct LinuxX86Timespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

static_assert(sizeof(LinuxX86Timespec32) == 8);
static_assert(offsetof(LinuxX86Timespec32, Seconds) == 0);
static_assert(offsetof(LinuxX86Timespec32, Nanoseconds) == 4);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool GuestPointerFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

bool IsValidTimespec(const timespec& Value) noexcept {
  return Value.tv_sec >= 0 && Value.tv_nsec >= 0 && Value.tv_nsec < 1'000'000'000L;
}

int CopyTimespecFromGuest(std::uint64_t Address, timespec* Value) noexcept {
  if (!GuestPointerFits(Address, sizeof(*Value))) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Value));
}

int CopyTimespecToGuest(std::uint64_t Address, const timespec* Value) noexcept {
  if (!GuestPointerFits(Address, sizeof(*Value))) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Value, sizeof(*Value));
}

int CopyTimespec32FromGuest(std::uint64_t Address, LinuxX86Timespec32* Value) noexcept {
  if (!GuestPointerFits(Address, sizeof(*Value))) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Value));
}

int CopyTimespec32ToGuest(std::uint64_t Address, const LinuxX86Timespec32* Value) noexcept {
  if (!GuestPointerFits(Address, sizeof(*Value))) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Value, sizeof(*Value));
}

timespec ToHostTimespec(const LinuxX86Timespec32& Value) noexcept {
  return {Value.Seconds, Value.Nanoseconds};
}

LinuxX86Timespec32 ToGuestTimespec(const timespec& Value) noexcept {
  return {static_cast<std::int32_t>(Value.tv_sec), static_cast<std::int32_t>(Value.tv_nsec)};
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestNanosleep(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest, std::uint64_t GuestRemaining) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  timespec Request {};
  const int RequestCopyError = CopyTimespecFromGuest(GuestRequest, &Request);
  if (RequestCopyError != 0) {
    return ErrorResult(RequestCopyError);
  }
  if (!IsValidTimespec(Request)) {
    return ErrorResult(EINVAL);
  }

  timespec Remaining {};
  errno = 0;
  const int Result = ::nanosleep(&Request, GuestRemaining == 0 ? nullptr : &Remaining);
  const int Error = Result == 0 ? 0 : (errno != 0 ? errno : EIO);
  if (Result == 0 || Error == EINTR) {
    WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
  }
  if (Result == 0) {
    return 0;
  }

  if (Error == EINTR && GuestRemaining != 0) {
    const int RemainingCopyError = CopyTimespecToGuest(GuestRemaining, &Remaining);
    if (RemainingCopyError != 0) {
      return ErrorResult(RemainingCopyError);
    }
  }
  return ErrorResult(Error);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestClockNanosleep(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::int32_t Flags, std::uint64_t GuestRequest, std::uint64_t GuestRemaining) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  timespec Request {};
  const int RequestCopyError = CopyTimespecFromGuest(GuestRequest, &Request);
  if (RequestCopyError != 0) {
    return ErrorResult(RequestCopyError);
  }
  if (!IsValidTimespec(Request) || (Flags & ~TIMER_ABSTIME) != 0) {
    return ErrorResult(EINVAL);
  }

  const bool Absolute = (Flags & TIMER_ABSTIME) != 0;
  timespec Remaining {};
  const int Error = ::clock_nanosleep(static_cast<clockid_t>(Clock), Flags, &Request, Absolute || GuestRemaining == 0 ? nullptr : &Remaining);
  if (Error == 0 || Error == EINTR) {
    WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
  }
  if (Error == EINTR && !Absolute && GuestRemaining != 0) {
    const int RemainingCopyError = CopyTimespecToGuest(GuestRemaining, &Remaining);
    if (RemainingCopyError != 0) {
      return ErrorResult(RemainingCopyError);
    }
  }
  return Error == 0 ? 0 : ErrorResult(Error);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestNanosleep32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest, std::uint64_t GuestRemaining) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  LinuxX86Timespec32 GuestRequest32 {};
  const int RequestCopyError = CopyTimespec32FromGuest(GuestRequest, &GuestRequest32);
  if (RequestCopyError != 0) {
    return ErrorResult(RequestCopyError);
  }
  const timespec Request = ToHostTimespec(GuestRequest32);
  if (!IsValidTimespec(Request)) {
    return ErrorResult(EINVAL);
  }

  timespec Remaining {};
  errno = 0;
  const int Result = ::nanosleep(&Request, GuestRemaining == 0 ? nullptr : &Remaining);
  const int Error = Result == 0 ? 0 : (errno != 0 ? errno : EIO);
  if (Result == 0 || Error == EINTR) {
    WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
  }
  if (Result == 0) {
    return 0;
  }

  if (Error == EINTR && GuestRemaining != 0) {
    const LinuxX86Timespec32 GuestRemaining32 = ToGuestTimespec(Remaining);
    const int RemainingCopyError = CopyTimespec32ToGuest(GuestRemaining, &GuestRemaining32);
    if (RemainingCopyError != 0) {
      return ErrorResult(RemainingCopyError);
    }
  }
  return ErrorResult(Error);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestClockNanosleep32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::int32_t Flags, std::uint64_t GuestRequest, std::uint64_t GuestRemaining) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  LinuxX86Timespec32 GuestRequest32 {};
  const int RequestCopyError = CopyTimespec32FromGuest(GuestRequest, &GuestRequest32);
  if (RequestCopyError != 0) {
    return ErrorResult(RequestCopyError);
  }
  const timespec Request = ToHostTimespec(GuestRequest32);
  if (!IsValidTimespec(Request) || (Flags & ~TIMER_ABSTIME) != 0) {
    return ErrorResult(EINVAL);
  }

  const bool Absolute = (Flags & TIMER_ABSTIME) != 0;
  timespec Remaining {};
  const int Error = ::clock_nanosleep(static_cast<clockid_t>(Clock), Flags, &Request, Absolute || GuestRemaining == 0 ? nullptr : &Remaining);
  if (Error == 0 || Error == EINTR) {
    WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
  }
  if (Error == EINTR && !Absolute && GuestRemaining != 0) {
    const LinuxX86Timespec32 GuestRemaining32 = ToGuestTimespec(Remaining);
    const int RemainingCopyError = CopyTimespec32ToGuest(GuestRemaining, &GuestRemaining32);
    if (RemainingCopyError != 0) {
      return ErrorResult(RemainingCopyError);
    }
  }
  return Error == 0 ? 0 : ErrorResult(Error);
}
