// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestPosixTimer.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <asm/unistd.h>
#include <signal.h>
#include <sys/syscall.h>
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

struct GuestSigevent64 {
  std::uint64_t ValueBits;
  std::int32_t Signal;
  std::int32_t Notify;
  std::array<std::byte, 48> NotifyData;
};

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct GuestItimerspec32 {
  GuestTimespec32 Interval;
  GuestTimespec32 Value;
};

struct GuestSigevent32 {
  std::uint32_t ValueBits;
  std::int32_t Signal;
  std::int32_t Notify;
  std::array<std::byte, 52> NotifyData;
};

static_assert(sizeof(void*) == 8);
static_assert(sizeof(long) == 8);
static_assert(sizeof(time_t) == 8);
static_assert(sizeof(GuestTimespec64) == 16);
static_assert(offsetof(GuestTimespec64, Seconds) == 0);
static_assert(offsetof(GuestTimespec64, Nanoseconds) == 8);
static_assert(sizeof(GuestItimerspec64) == 32);
static_assert(offsetof(GuestItimerspec64, Interval) == 0);
static_assert(offsetof(GuestItimerspec64, Value) == 16);
static_assert(sizeof(GuestSigevent64) == 64);
static_assert(offsetof(GuestSigevent64, ValueBits) == 0);
static_assert(offsetof(GuestSigevent64, Signal) == 8);
static_assert(offsetof(GuestSigevent64, Notify) == 12);
static_assert(offsetof(GuestSigevent64, NotifyData) == 16);
static_assert(sizeof(GuestTimespec32) == 8);
static_assert(offsetof(GuestTimespec32, Seconds) == 0);
static_assert(offsetof(GuestTimespec32, Nanoseconds) == 4);
static_assert(sizeof(GuestItimerspec32) == 16);
static_assert(offsetof(GuestItimerspec32, Interval) == 0);
static_assert(offsetof(GuestItimerspec32, Value) == 8);
static_assert(sizeof(GuestSigevent32) == 64);
static_assert(offsetof(GuestSigevent32, ValueBits) == 0);
static_assert(offsetof(GuestSigevent32, Signal) == 4);
static_assert(offsetof(GuestSigevent32, Notify) == 8);
static_assert(offsetof(GuestSigevent32, NotifyData) == 12);
static_assert(sizeof(struct sigevent) == 64);
static_assert(alignof(struct sigevent) == 8);
static_assert(offsetof(struct sigevent, sigev_value) == 0);
static_assert(offsetof(struct sigevent, sigev_signo) == 8);
static_assert(offsetof(struct sigevent, sigev_notify) == 12);
static_assert(sizeof(struct timespec) == 16);
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(struct itimerspec) == 32);
static_assert(offsetof(struct itimerspec, it_interval) == 0);
static_assert(offsetof(struct itimerspec, it_value) == 16);

static_assert(SYS_timer_create == __NR_timer_create);
static_assert(SYS_timer_settime == __NR_timer_settime);
static_assert(SYS_timer_gettime == __NR_timer_gettime);
static_assert(SYS_timer_getoverrun == __NR_timer_getoverrun);
static_assert(SYS_timer_delete == __NR_timer_delete);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t ErrnoResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool FitsGuestRange64(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return Address <= UINTPTR_MAX;
  }
  return Address != 0 && Address <= UINTPTR_MAX && static_cast<std::uint64_t>(Size - 1) <= UINTPTR_MAX - Address;
}

bool FitsGuestRange32(std::uint64_t Address, std::size_t Size) noexcept {
  constexpr std::uint64_t GuestAddressSpaceSize = std::uint64_t {1} << 32;
  if (Size == 0) {
    return Address <= UINT32_MAX;
  }
  return Address != 0 && Address <= UINT32_MAX && static_cast<std::uint64_t>(Size) <= GuestAddressSpaceSize - Address;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, void* HostDestination,
                   std::size_t Size) noexcept {
  return FitsGuestRange64(Address, Size) &&
         Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, const void* HostSource,
                 std::size_t Size) noexcept {
  return FitsGuestRange64(Address, Size) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

bool CopyFromGuest32(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, void* HostDestination,
                     std::size_t Size) noexcept {
  return FitsGuestRange32(Address, Size) &&
         Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest32(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, const void* HostSource,
                   std::size_t Size) noexcept {
  return FitsGuestRange32(Address, Size) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

long Syscall1(long Number, long A0) noexcept {
  return ::syscall(Number, A0, 0L, 0L, 0L, 0L, 0L);
}

long Syscall2(long Number, long A0, long A1) noexcept {
  return ::syscall(Number, A0, A1, 0L, 0L, 0L, 0L);
}

long Syscall3(long Number, long A0, long A1, long A2) noexcept {
  return ::syscall(Number, A0, A1, A2, 0L, 0L, 0L);
}

long Syscall4(long Number, long A0, long A1, long A2, long A3) noexcept {
  return ::syscall(Number, A0, A1, A2, A3, 0L, 0L);
}

long MachineWord(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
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

struct sigevent ToHost(const GuestSigevent64& Guest) noexcept {
  struct sigevent Host {};
  // Preserve the sigval union as opaque guest bits. For SIGEV_THREAD_ID the
  // first word of NotifyData is the kernel TID; for SIGEV_THREAD the kernel
  // returns its native unsupported-event error without a host callback shim.
  std::memcpy(&Host.sigev_value, &Guest.ValueBits, sizeof(Guest.ValueBits));
  Host.sigev_signo = Guest.Signal;
  Host.sigev_notify = Guest.Notify;
  std::memcpy(reinterpret_cast<std::byte*>(&Host) + offsetof(struct sigevent, sigev_notify) + sizeof(Host.sigev_notify),
              Guest.NotifyData.data(), Guest.NotifyData.size());
  return Host;
}

struct sigevent ToHost32(const GuestSigevent32& Guest) noexcept {
  struct sigevent Host {};
  Host.sigev_value.sival_int = std::bit_cast<std::int32_t>(Guest.ValueBits);
  Host.sigev_signo = Guest.Signal;
  Host.sigev_notify = Guest.Notify;
  if (Guest.Notify == SIGEV_THREAD_ID) {
    std::int32_t ThreadID {};
    std::memcpy(&ThreadID, Guest.NotifyData.data(), sizeof(ThreadID));
    Host.sigev_notify_thread_id = ThreadID;
  }
  // SIGEV_THREAD carries guest function/attribute pointers in the 32-bit union.
  // A raw kernel timer syscall does not implement that libc callback mode, so
  // never reinterpret those guest addresses as host callback pointers.
  return Host;
}

std::uint64_t TimerCreate(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                          std::uint64_t GuestTimerID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestSigevent64 GuestEventValue {};
  struct sigevent HostEvent {};
  const struct sigevent* HostEventPointer = nullptr;
  if (GuestEvent != 0) {
    if (!CopyFromGuest(Frame, GuestEvent, &GuestEventValue, sizeof(GuestEventValue))) {
      return ErrorResult(EFAULT);
    }
    HostEvent = ToHost(GuestEventValue);
    HostEventPointer = &HostEvent;
  }

  // Linux timer IDs are signed 32-bit integers even though libc may expose an
  // opaque pointer-shaped timer_t on the wasm64 host ABI.
  std::int32_t HostTimerID {};
  errno = 0;
  const long Result = Syscall3(SYS_timer_create, static_cast<long>(ClockID), MachineWord(HostEventPointer),
                               MachineWord(&HostTimerID));
  if (Result == -1) {
    return ErrnoResult();
  }

  if (!CopyToGuest(Frame, GuestTimerID, &HostTimerID, sizeof(HostTimerID))) {
    // The timer exists now; remove it if publishing its kernel ID failed.
    (void)Syscall1(SYS_timer_delete, static_cast<long>(HostTimerID));
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t TimerCreate32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                            std::uint64_t GuestTimerID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestSigevent32 GuestEventValue {};
  struct sigevent HostEvent {};
  const struct sigevent* HostEventPointer = nullptr;
  if (GuestEvent != 0) {
    if (!CopyFromGuest32(Frame, GuestEvent, &GuestEventValue, sizeof(GuestEventValue))) {
      return ErrorResult(EFAULT);
    }
    HostEvent = ToHost32(GuestEventValue);
    HostEventPointer = &HostEvent;
  }

  std::int32_t HostTimerID {};
  errno = 0;
  const long Result = Syscall3(SYS_timer_create, static_cast<long>(ClockID), MachineWord(HostEventPointer),
                               MachineWord(&HostTimerID));
  if (Result == -1) {
    return ErrnoResult();
  }

  if (!CopyToGuest32(Frame, GuestTimerID, &HostTimerID, sizeof(HostTimerID))) {
    (void)Syscall1(SYS_timer_delete, static_cast<long>(HostTimerID));
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t TimerDelete(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (TimerID < 0) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  errno = 0;
  const long Result = Syscall1(SYS_timer_delete, static_cast<long>(TimerID));
  return Result == -1 ? ErrnoResult() : static_cast<std::uint64_t>(Result);
}

std::uint64_t TimerGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                           std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (TimerID < 0) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerspec HostValue {};
  errno = 0;
  const long Result = Syscall2(SYS_timer_gettime, static_cast<long>(TimerID), MachineWord(&HostValue));
  if (Result == -1) {
    return ErrnoResult();
  }
  const GuestItimerspec64 GuestValue = FromHost(HostValue);
  return CopyToGuest(Frame, GuestCurrentValue, &GuestValue, sizeof(GuestValue)) ? 0 : ErrorResult(EFAULT);
}

std::uint64_t TimerGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                             std::uint64_t GuestCurrentValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (TimerID < 0) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct itimerspec HostValue {};
  errno = 0;
  const long Result = Syscall2(SYS_timer_gettime, static_cast<long>(TimerID), MachineWord(&HostValue));
  if (Result == -1) {
    return ErrnoResult();
  }
  const GuestItimerspec32 GuestValue = FromHost32(HostValue);
  if (!CopyToGuest32(Frame, GuestCurrentValue, &GuestValue, sizeof(GuestValue))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t TimerSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestItimerspec64 GuestNew {};
  if (!CopyFromGuest(Frame, GuestNewValue, &GuestNew, sizeof(GuestNew))) {
    return ErrorResult(EFAULT);
  }
  const struct itimerspec HostNew = ToHost(GuestNew);
  struct itimerspec HostOld {};
  struct itimerspec* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;

  errno = 0;
  const long Result = Syscall4(SYS_timer_settime, static_cast<long>(TimerID), static_cast<long>(Flags),
                               MachineWord(&HostNew), MachineWord(HostOldPointer));
  if (Result == -1) {
    return ErrnoResult();
  }

  // A copyout fault after a successful update does not roll back the timer.
  if (GuestOldValue != 0) {
    const GuestItimerspec64 GuestOld = FromHost(HostOld);
    if (!CopyToGuest(Frame, GuestOldValue, &GuestOld, sizeof(GuestOld))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t TimerSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                             std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestItimerspec32 GuestNew {};
  if (!CopyFromGuest32(Frame, GuestNewValue, &GuestNew, sizeof(GuestNew))) {
    return ErrorResult(EFAULT);
  }
  const struct itimerspec HostNew = ToHost(GuestNew);
  struct itimerspec HostOld {};
  struct itimerspec* HostOldPointer = GuestOldValue == 0 ? nullptr : &HostOld;

  errno = 0;
  const long Result = Syscall4(SYS_timer_settime, static_cast<long>(TimerID), static_cast<long>(Flags),
                               MachineWord(&HostNew), MachineWord(HostOldPointer));
  if (Result == -1) {
    return ErrnoResult();
  }

  if (GuestOldValue != 0) {
    const GuestItimerspec32 GuestOld = FromHost32(HostOld);
    if (!CopyToGuest32(Frame, GuestOldValue, &GuestOld, sizeof(GuestOld))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t TimerGetoverrun(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (TimerID < 0) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  errno = 0;
  const long Result = Syscall1(SYS_timer_getoverrun, static_cast<long>(TimerID));
  return Result == -1 ? ErrnoResult() : static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerCreate(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                        std::uint64_t GuestTimerID) {
  return TimerCreate(Frame, ClockID, GuestEvent, GuestTimerID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerCreate32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                          std::uint64_t GuestTimerID) {
  return TimerCreate32(Frame, ClockID, GuestEvent, GuestTimerID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerDelete(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID) {
  return TimerDelete(Frame, TimerID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::uint64_t GuestCurrentValue) {
  return TimerGettime(Frame, TimerID, GuestCurrentValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                           std::uint64_t GuestCurrentValue) {
  return TimerGettime32(Frame, TimerID, GuestCurrentValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                         std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  return TimerSettime(Frame, TimerID, Flags, GuestNewValue, GuestOldValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue) {
  return TimerSettime32(Frame, TimerID, Flags, GuestNewValue, GuestOldValue);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGetoverrun(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID) {
  return TimerGetoverrun(Frame, TimerID);
}
