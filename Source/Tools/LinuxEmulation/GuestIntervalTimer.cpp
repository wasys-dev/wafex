// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestIntervalTimer.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <sys/time.h>

namespace {
struct GuestTimeval64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct GuestItimerval64 {
  GuestTimeval64 Interval;
  GuestTimeval64 Value;
};

struct GuestTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct GuestItimerval32 {
  GuestTimeval32 Interval;
  GuestTimeval32 Value;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 interval timers require 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 timeval fields require 64-bit long");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "x86-64 timeval seconds require 64-bit time_t");
static_assert(sizeof(suseconds_t) == sizeof(std::int64_t), "x86-64 timeval microseconds require 64-bit suseconds_t");
static_assert(sizeof(GuestTimeval64) == 16);
static_assert(offsetof(GuestTimeval64, Seconds) == 0);
static_assert(offsetof(GuestTimeval64, Microseconds) == 8);
static_assert(sizeof(GuestItimerval64) == 32);
static_assert(offsetof(GuestItimerval64, Interval) == 0);
static_assert(offsetof(GuestItimerval64, Value) == 16);
static_assert(sizeof(GuestTimeval32) == 8);
static_assert(offsetof(GuestTimeval32, Seconds) == 0);
static_assert(offsetof(GuestTimeval32, Microseconds) == 4);
static_assert(sizeof(GuestItimerval32) == 16);
static_assert(offsetof(GuestItimerval32, Interval) == 0);
static_assert(offsetof(GuestItimerval32, Value) == 8);

static_assert(sizeof(struct timeval) == 16);
static_assert(offsetof(struct timeval, tv_sec) == 0);
static_assert(offsetof(struct timeval, tv_usec) == 8);
static_assert(sizeof(struct itimerval) == 32);
static_assert(offsetof(struct itimerval, it_interval) == 0);
static_assert(offsetof(struct itimerval, it_value) == 16);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t ErrnoResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool GuestRangeFits64(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

bool GuestRangeFits32(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINT32_MAX && Size <= UINT32_MAX - Address;
}

struct itimerval ToHost(const GuestItimerval64& Guest) noexcept {
  struct itimerval Host {};
  Host.it_interval.tv_sec = static_cast<decltype(Host.it_interval.tv_sec)>(Guest.Interval.Seconds);
  Host.it_interval.tv_usec = static_cast<decltype(Host.it_interval.tv_usec)>(Guest.Interval.Microseconds);
  Host.it_value.tv_sec = static_cast<decltype(Host.it_value.tv_sec)>(Guest.Value.Seconds);
  Host.it_value.tv_usec = static_cast<decltype(Host.it_value.tv_usec)>(Guest.Value.Microseconds);
  return Host;
}

GuestItimerval64 FromHost(const struct itimerval& Host) noexcept {
  return GuestItimerval64 {
    .Interval = {static_cast<std::int64_t>(Host.it_interval.tv_sec), static_cast<std::int64_t>(Host.it_interval.tv_usec)},
    .Value = {static_cast<std::int64_t>(Host.it_value.tv_sec), static_cast<std::int64_t>(Host.it_value.tv_usec)},
  };
}

struct itimerval ToHost(const GuestItimerval32& Guest) noexcept {
  struct itimerval Host {};
  Host.it_interval.tv_sec = static_cast<decltype(Host.it_interval.tv_sec)>(Guest.Interval.Seconds);
  Host.it_interval.tv_usec = static_cast<decltype(Host.it_interval.tv_usec)>(Guest.Interval.Microseconds);
  Host.it_value.tv_sec = static_cast<decltype(Host.it_value.tv_sec)>(Guest.Value.Seconds);
  Host.it_value.tv_usec = static_cast<decltype(Host.it_value.tv_usec)>(Guest.Value.Microseconds);
  return Host;
}

GuestItimerval32 FromHost32(const struct itimerval& Host) noexcept {
  const auto Narrow = [](auto Value) noexcept {
    return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
  };
  return GuestItimerval32 {
    .Interval = {Narrow(Host.it_interval.tv_sec), Narrow(Host.it_interval.tv_usec)},
    .Value = {Narrow(Host.it_value.tv_sec), Narrow(Host.it_value.tv_usec)},
  };
}

bool CopyFromGuest(std::uint64_t Address, GuestItimerval64* Value) noexcept {
  return GuestRangeFits64(Address, sizeof(*Value)) &&
         Wasm64CopyFromUser(Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Value)) == 0;
}

bool CopyToGuest(std::uint64_t Address, const GuestItimerval64& Value) noexcept {
  return GuestRangeFits64(Address, sizeof(Value)) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), &Value, sizeof(Value)) == 0;
}

bool CopyFromGuest32(std::uint64_t Address, GuestItimerval32* Value) noexcept {
  return GuestRangeFits32(Address, sizeof(*Value)) &&
         Wasm64CopyFromUser(Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Value)) == 0;
}

bool CopyToGuest32(std::uint64_t Address, const GuestItimerval32& Value) noexcept {
  return GuestRangeFits32(Address, sizeof(Value)) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), &Value, sizeof(Value)) == 0;
}

bool IsValidItimerWhich(std::int32_t Which) noexcept {
  return Which >= ITIMER_REAL && Which <= ITIMER_PROF;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetitimer(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (!IsValidItimerWhich(Which)) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerval HostCurrent {};
  errno = 0;
  if (::getitimer(Which, &HostCurrent) != 0) {
    return ErrnoResult();
  }

  const GuestItimerval64 GuestCurrent = FromHost(HostCurrent);
  return CopyToGuest(GuestCurrentValue, GuestCurrent) ? 0 : ErrorResult(EFAULT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetitimer(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestNewValue,
                      std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerval HostNew {};
  const struct itimerval* HostNewPointer = nullptr;
  if (GuestNewValue != 0) {
    GuestItimerval64 GuestNewValueCopy {};
    if (!CopyFromGuest(GuestNewValue, &GuestNewValueCopy)) {
      return ErrorResult(EFAULT);
    }
    HostNew = ToHost(GuestNewValueCopy);
    HostNewPointer = &HostNew;
  }
  if (!IsValidItimerWhich(Which)) {
    return ErrorResult(EINVAL);
  }

  struct itimerval HostOld {};
  struct itimerval* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;
  errno = 0;
  if (::setitimer(Which, HostNewPointer, HostOldPointer) != 0) {
    return ErrnoResult();
  }

  if (GuestOldValue != 0) {
    const GuestItimerval64 GuestOld = FromHost(HostOld);
    if (!CopyToGuest(GuestOldValue, GuestOld)) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetitimer32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which,
                        std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (!IsValidItimerWhich(Which)) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerval HostCurrent {};
  errno = 0;
  if (::getitimer(Which, &HostCurrent) != 0) {
    return ErrnoResult();
  }

  const GuestItimerval32 GuestCurrent = FromHost32(HostCurrent);
  return CopyToGuest32(GuestCurrentValue, GuestCurrent) ? 0 : ErrorResult(EFAULT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetitimer32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestNewValue,
                        std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerval HostNew {};
  const struct itimerval* HostNewPointer = nullptr;
  if (GuestNewValue != 0) {
    GuestItimerval32 GuestNewValueCopy {};
    if (!CopyFromGuest32(GuestNewValue, &GuestNewValueCopy)) {
      return ErrorResult(EFAULT);
    }
    HostNew = ToHost(GuestNewValueCopy);
    HostNewPointer = &HostNew;
  }
  if (!IsValidItimerWhich(Which)) {
    return ErrorResult(EINVAL);
  }

  struct itimerval HostOld {};
  struct itimerval* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;
  errno = 0;
  if (::setitimer(Which, HostNewPointer, HostOldPointer) != 0) {
    return ErrnoResult();
  }

  // Copyout failure occurs after the timer was changed and does not roll it back.
  if (GuestOldValue != 0) {
    const GuestItimerval32 GuestOld = FromHost32(HostOld);
    if (!CopyToGuest32(GuestOldValue, GuestOld)) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}
