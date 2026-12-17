// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestScheduler.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

namespace {
struct GuestTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

int CopyPriorityFromGuest(std::uint64_t Address, std::int32_t* Priority) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Priority)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Priority, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Priority));
}

int CopyPriorityToGuest(std::uint64_t Address, const std::int32_t* Priority) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Priority)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Priority, sizeof(*Priority));
}

template<typename T>
int CopyIntervalToGuest(std::uint64_t Address, const T& Value) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(T)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), &Value, sizeof(T));
}

int GetHostSchedRRInterval(std::int32_t Pid, struct timespec* HostInterval, std::uint64_t* Result) noexcept {
  errno = 0;
  const long HostResult =
    Wafex::HostSyscall(SYS_sched_rr_get_interval, static_cast<long>(Pid), static_cast<long>(reinterpret_cast<std::uintptr_t>(HostInterval)));
  if (HostResult == -1) {
    const int Error = errno;
    return Error != 0 ? Error : EIO;
  }
  *Result = static_cast<std::uint64_t>(HostResult);
  return 0;
}

std::int32_t NarrowTime32(std::int64_t Value) noexcept {
  // The pinned kernel's put_old_timespec32 assigns s64 values to s32 fields
  // and copies the resulting two's-complement wire record without EOVERFLOW.
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
}
} // namespace

static_assert(sizeof(void*) == sizeof(std::uint64_t), "scheduler helpers require 64-bit host pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "scheduler syscall arguments require 64-bit machine words");
static_assert(sizeof(pid_t) == sizeof(std::int32_t), "Linux pid_t must be 32 bits");
static_assert(sizeof(std::int32_t) == 4 && sizeof(GuestTimespec64) == 16 && offsetof(GuestTimespec64, Seconds) == 0 &&
                offsetof(GuestTimespec64, Nanoseconds) == 8,
              "x86-64 scheduler wire records must use 32-bit priority and 16-byte timespec");
static_assert(sizeof(GuestTimespec32) == 8 && offsetof(GuestTimespec32, Seconds) == 0 && offsetof(GuestTimespec32, Nanoseconds) == 4,
              "i386 scheduler wire record must be two adjacent signed 32-bit values");
static_assert(sizeof(timespec) == 16 && offsetof(timespec, tv_sec) == 0 && offsetof(timespec, tv_nsec) == 8 &&
                sizeof(((timespec*)nullptr)->tv_sec) == 8 && sizeof(((timespec*)nullptr)->tv_nsec) == 8,
              "host scheduler timespec must match the x86-64 ABI");

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedGetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux's sched_param syscall wire record contains only sched_priority.
  // Avoid passing libc's potentially padded sched_param object to the kernel.
  std::int32_t HostPriority {};
  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_sched_getparam, static_cast<long>(Pid), static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostPriority)));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  const int CopyError = CopyPriorityToGuest(GuestParam, &HostPriority);
  return CopyError == 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(CopyError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedSetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::int32_t HostPriority {};
  const int CopyError = CopyPriorityFromGuest(GuestParam, &HostPriority);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_sched_setparam, static_cast<long>(Pid), static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostPriority)));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedSetscheduler(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::int32_t Policy, std::uint64_t GuestParam) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::int32_t HostPriority {};
  const int CopyError = CopyPriorityFromGuest(GuestParam, &HostPriority);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_sched_setscheduler, static_cast<long>(Pid), static_cast<long>(Policy),
                         static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostPriority)));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedRRGetInterval(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostInterval {};
  std::uint64_t Result {};
  const int HostError = GetHostSchedRRInterval(Pid, &HostInterval, &Result);
  if (HostError != 0) {
    return ErrorResult(HostError);
  }

  const GuestTimespec64 GuestValue {static_cast<std::int64_t>(HostInterval.tv_sec), static_cast<std::int64_t>(HostInterval.tv_nsec)};
  const int CopyError = CopyIntervalToGuest(GuestInterval, GuestValue);
  return CopyError == 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(CopyError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedRRGetInterval32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostInterval {};
  std::uint64_t Result {};
  const int HostError = GetHostSchedRRInterval(Pid, &HostInterval, &Result);
  if (HostError != 0) {
    return ErrorResult(HostError);
  }

  const GuestTimespec32 GuestValue {NarrowTime32(static_cast<std::int64_t>(HostInterval.tv_sec)),
                                    NarrowTime32(static_cast<std::int64_t>(HostInterval.tv_nsec))};
  const int CopyError = CopyIntervalToGuest(GuestInterval, GuestValue);
  return CopyError == 0 ? Result : ErrorResult(CopyError);
}
