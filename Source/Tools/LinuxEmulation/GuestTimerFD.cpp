// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestTimerFD.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/timerfd.h>
#include <time.h>

namespace {
struct GuestTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct GuestItimerspec64 {
  GuestTimespec64 Interval;
  GuestTimespec64 Value;
};

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct GuestItimerspec32 {
  GuestTimespec32 Interval;
  GuestTimespec32 Value;
};

static_assert(sizeof(GuestTimespec64) == 16);
static_assert(offsetof(GuestTimespec64, Seconds) == 0);
static_assert(offsetof(GuestTimespec64, Nanoseconds) == 8);
static_assert(sizeof(GuestItimerspec64) == 32);
static_assert(offsetof(GuestItimerspec64, Interval) == 0);
static_assert(offsetof(GuestItimerspec64, Value) == 16);
static_assert(sizeof(GuestTimespec32) == 8);
static_assert(offsetof(GuestTimespec32, Seconds) == 0);
static_assert(offsetof(GuestTimespec32, Nanoseconds) == 4);
static_assert(sizeof(GuestItimerspec32) == 16);
static_assert(offsetof(GuestItimerspec32, Interval) == 0);
static_assert(offsetof(GuestItimerspec32, Value) == 8);
static_assert(sizeof(time_t) == 8);
static_assert(sizeof(long) == 8);
static_assert(sizeof(struct timespec) == 16);
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(struct itimerspec) == 32);
static_assert(offsetof(struct itimerspec, it_interval) == 0);
static_assert(offsetof(struct itimerspec, it_value) == 16);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool FitsGuestRange64(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return Address <= UINTPTR_MAX;
  }
  return Address != 0 && Address <= UINTPTR_MAX && static_cast<std::uint64_t>(Size - 1) <= UINTPTR_MAX - Address;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, void* HostDestination,
                   std::size_t Size) noexcept {
  return FitsGuestRange64(Address, Size) &&
         WafexPrepareGuestRangeForIO(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Read) == 0 &&
         Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, const void* HostSource,
                 std::size_t Size) noexcept {
  return FitsGuestRange64(Address, Size) &&
         WafexPrepareGuestRangeForIO(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Write) == 0 &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

bool FitsGuestRange32(std::uint64_t Address, std::size_t Size) noexcept {
  constexpr std::uint64_t GuestAddressSpaceSize = std::uint64_t {1} << 32;
  if (Address > UINT32_MAX || (Size != 0 && Address == 0)) {
    return false;
  }
  return static_cast<std::uint64_t>(Size) <= GuestAddressSpaceSize - Address;
}

bool CopyFromGuest32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, void* HostDestination,
                     std::size_t Size) noexcept {
  return FitsGuestRange32(Address, Size) &&
         WafexPrepareGuestRangeForIO(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Read) == 0 &&
         Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, const void* HostSource,
                   std::size_t Size) noexcept {
  return FitsGuestRange32(Address, Size) &&
         WafexPrepareGuestRangeForIO(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Write) == 0 &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

struct itimerspec ToHost(const GuestItimerspec64& Guest) noexcept {
  struct itimerspec Host {};
  Host.it_interval.tv_sec = static_cast<decltype(Host.it_interval.tv_sec)>(Guest.Interval.Seconds);
  Host.it_interval.tv_nsec = static_cast<decltype(Host.it_interval.tv_nsec)>(Guest.Interval.Nanoseconds);
  Host.it_value.tv_sec = static_cast<decltype(Host.it_value.tv_sec)>(Guest.Value.Seconds);
  Host.it_value.tv_nsec = static_cast<decltype(Host.it_value.tv_nsec)>(Guest.Value.Nanoseconds);
  return Host;
}

GuestItimerspec64 FromHost(const struct itimerspec& Host) noexcept {
  return GuestItimerspec64 {
    .Interval = {static_cast<std::int64_t>(Host.it_interval.tv_sec), static_cast<std::int64_t>(Host.it_interval.tv_nsec)},
    .Value = {static_cast<std::int64_t>(Host.it_value.tv_sec), static_cast<std::int64_t>(Host.it_value.tv_nsec)},
  };
}

struct itimerspec ToHost(const GuestItimerspec32& Guest) noexcept {
  struct itimerspec Host {};
  Host.it_interval.tv_sec = static_cast<decltype(Host.it_interval.tv_sec)>(Guest.Interval.Seconds);
  Host.it_interval.tv_nsec = static_cast<decltype(Host.it_interval.tv_nsec)>(Guest.Interval.Nanoseconds);
  Host.it_value.tv_sec = static_cast<decltype(Host.it_value.tv_sec)>(Guest.Value.Seconds);
  Host.it_value.tv_nsec = static_cast<decltype(Host.it_value.tv_nsec)>(Guest.Value.Nanoseconds);
  return Host;
}

GuestItimerspec32 FromHost32(const struct itimerspec& Host) noexcept {
  const auto Narrow = [](auto Value) noexcept {
    return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
  };
  return GuestItimerspec32 {
    .Interval = {Narrow(Host.it_interval.tv_sec), Narrow(Host.it_interval.tv_nsec)},
    .Value = {Narrow(Host.it_value.tv_sec), Narrow(Host.it_value.tv_nsec)},
  };
}

std::uint64_t GuestTimerfdGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                 std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerspec HostValue {};
  errno = 0;
  if (::timerfd_gettime(FD, &HostValue) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  const GuestItimerspec64 GuestValue = FromHost(HostValue);
  if (!CopyToGuest(Frame, GuestCurrentValue, &GuestValue, sizeof(GuestValue))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t GuestTimerfdSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                                 std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestItimerspec64 GuestNew {};
  if (!CopyFromGuest(Frame, GuestNewValue, &GuestNew, sizeof(GuestNew))) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  const struct itimerspec HostNew = ToHost(GuestNew);

  struct itimerspec HostOld {};
  struct itimerspec* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;
  errno = 0;
  if (::timerfd_settime(FD, Flags, &HostNew, HostOldPointer) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  // A failed copyout after a successful set does not undo the timer update.
  if (GuestOldValue != 0) {
    const GuestItimerspec64 GuestOld = FromHost(HostOld);
    if (!CopyToGuest(Frame, GuestOldValue, &GuestOld, sizeof(GuestOld))) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}

std::uint64_t GuestTimerfdGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                   std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerspec HostValue {};
  errno = 0;
  if (::timerfd_gettime(FD, &HostValue) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  const GuestItimerspec32 GuestValue = FromHost32(HostValue);
  if (!CopyToGuest32(Frame, GuestCurrentValue, &GuestValue, sizeof(GuestValue))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t GuestTimerfdSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                                   std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestItimerspec32 GuestNew {};
  if (!CopyFromGuest32(Frame, GuestNewValue, &GuestNew, sizeof(GuestNew))) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  const struct itimerspec HostNew = ToHost(GuestNew);

  struct itimerspec HostOld {};
  struct itimerspec* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;
  errno = 0;
  if (::timerfd_settime(FD, Flags, &HostNew, HostOldPointer) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  // A failed copyout after a successful update does not undo the timer change.
  if (GuestOldValue != 0) {
    const GuestItimerspec32 GuestOld = FromHost32(HostOld);
    if (!CopyToGuest32(Frame, GuestOldValue, &GuestOld, sizeof(GuestOld))) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerfdGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                           std::uint64_t GuestCurrentValue) {
  return GuestTimerfdGettime(Frame, FD, GuestCurrentValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerfdSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  return GuestTimerfdSettime(Frame, FD, Flags, GuestNewValue, GuestOldValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerfdGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                             std::uint64_t GuestCurrentValue) {
  return GuestTimerfdGettime32(Frame, FD, GuestCurrentValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerfdSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                             std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  return GuestTimerfdSettime32(Frame, FD, Flags, GuestNewValue, GuestOldValue);
}
