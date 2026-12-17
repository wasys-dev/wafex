// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestResource.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Tools/LinuxEmulation/LinuxSyscalls/WasmSyscallNumbers.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
struct GuestTimeval64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct GuestRusage64 {
  GuestTimeval64 UserTime;
  GuestTimeval64 SystemTime;
  std::int64_t MaxRSS;
  std::int64_t IxRSS;
  std::int64_t IdRSS;
  std::int64_t IsRSS;
  std::int64_t MinorFaults;
  std::int64_t MajorFaults;
  std::int64_t Swaps;
  std::int64_t InputBlocks;
  std::int64_t OutputBlocks;
  std::int64_t MessagesSent;
  std::int64_t MessagesReceived;
  std::int64_t SignalsReceived;
  std::int64_t VoluntaryContextSwitches;
  std::int64_t InvoluntaryContextSwitches;
};

struct GuestRlimit32 {
  std::uint32_t Current;
  std::uint32_t Maximum;
};

struct GuestTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct GuestRusage32 {
  GuestTimeval32 UserTime;
  GuestTimeval32 SystemTime;
  std::int32_t MaxRSS;
  std::int32_t IxRSS;
  std::int32_t IdRSS;
  std::int32_t IsRSS;
  std::int32_t MinorFaults;
  std::int32_t MajorFaults;
  std::int32_t Swaps;
  std::int32_t InputBlocks;
  std::int32_t OutputBlocks;
  std::int32_t MessagesSent;
  std::int32_t MessagesReceived;
  std::int32_t SignalsReceived;
  std::int32_t VoluntaryContextSwitches;
  std::int32_t InvoluntaryContextSwitches;
};
} // namespace

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm resource helpers require 64-bit pointers");
static_assert(sizeof(rlim_t) == sizeof(std::uint64_t), "x86-64 rlimit values must be 64 bits");
static_assert(sizeof(struct rlimit) == 16 && offsetof(struct rlimit, rlim_cur) == 0 && offsetof(struct rlimit, rlim_max) == 8 &&
                sizeof(((struct rlimit*)nullptr)->rlim_cur) == 8 && sizeof(((struct rlimit*)nullptr)->rlim_max) == 8,
              "x86-64 rlimit must contain two 64-bit fields");
static_assert(sizeof(pid_t) == sizeof(std::int32_t), "Linux pid_t must be 32 bits");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 rusage counters must be 64 bits");
static_assert(sizeof(timeval) == 16 && offsetof(timeval, tv_sec) == 0 && offsetof(timeval, tv_usec) == 8 &&
                sizeof(((timeval*)nullptr)->tv_sec) == 8 && sizeof(((timeval*)nullptr)->tv_usec) == 8,
              "x86-64 rusage timevals must contain two 64-bit fields");
// musl reserves additional trailing storage in its public rusage. Only the
// kernel fields are translated to the fixed-size x86-64 record below.
static_assert(
  sizeof(struct rusage) >= sizeof(GuestRusage64) && offsetof(struct rusage, ru_utime) == 0 && offsetof(struct rusage, ru_stime) == 16 &&
    offsetof(struct rusage, ru_maxrss) == 32 && offsetof(struct rusage, ru_ixrss) == 40 && offsetof(struct rusage, ru_idrss) == 48 &&
    offsetof(struct rusage, ru_isrss) == 56 && offsetof(struct rusage, ru_minflt) == 64 && offsetof(struct rusage, ru_majflt) == 72 &&
    offsetof(struct rusage, ru_nswap) == 80 && offsetof(struct rusage, ru_inblock) == 88 && offsetof(struct rusage, ru_oublock) == 96 &&
    offsetof(struct rusage, ru_msgsnd) == 104 && offsetof(struct rusage, ru_msgrcv) == 112 && offsetof(struct rusage, ru_nsignals) == 120 &&
    offsetof(struct rusage, ru_nvcsw) == 128 && offsetof(struct rusage, ru_nivcsw) == 136,
  "host rusage fields must match the x86-64 ABI");
static_assert(sizeof(GuestTimeval64) == 16 && offsetof(GuestTimeval64, Seconds) == 0 && offsetof(GuestTimeval64, Microseconds) == 8);
static_assert(sizeof(GuestRusage64) == 144 && offsetof(GuestRusage64, UserTime) == 0 && offsetof(GuestRusage64, SystemTime) == 16 &&
              offsetof(GuestRusage64, MaxRSS) == 32 && offsetof(GuestRusage64, IxRSS) == 40 && offsetof(GuestRusage64, IdRSS) == 48 &&
              offsetof(GuestRusage64, IsRSS) == 56 && offsetof(GuestRusage64, MinorFaults) == 64 &&
              offsetof(GuestRusage64, MajorFaults) == 72 && offsetof(GuestRusage64, Swaps) == 80 && offsetof(GuestRusage64, InputBlocks) == 88 &&
              offsetof(GuestRusage64, OutputBlocks) == 96 && offsetof(GuestRusage64, MessagesSent) == 104 &&
              offsetof(GuestRusage64, MessagesReceived) == 112 && offsetof(GuestRusage64, SignalsReceived) == 120 &&
              offsetof(GuestRusage64, VoluntaryContextSwitches) == 128 && offsetof(GuestRusage64, InvoluntaryContextSwitches) == 136);
static_assert(sizeof(GuestRlimit32) == 8 && offsetof(GuestRlimit32, Current) == 0 && offsetof(GuestRlimit32, Maximum) == 4);
static_assert(sizeof(GuestTimeval32) == 8 && offsetof(GuestTimeval32, Seconds) == 0 && offsetof(GuestTimeval32, Microseconds) == 4);
static_assert(sizeof(GuestRusage32) == 72 && offsetof(GuestRusage32, UserTime) == 0 && offsetof(GuestRusage32, SystemTime) == 8 &&
              offsetof(GuestRusage32, MaxRSS) == 16 && offsetof(GuestRusage32, IxRSS) == 20 && offsetof(GuestRusage32, IdRSS) == 24 &&
              offsetof(GuestRusage32, IsRSS) == 28 && offsetof(GuestRusage32, MinorFaults) == 32 &&
              offsetof(GuestRusage32, MajorFaults) == 36 && offsetof(GuestRusage32, Swaps) == 40 &&
              offsetof(GuestRusage32, InputBlocks) == 44 && offsetof(GuestRusage32, OutputBlocks) == 48 &&
              offsetof(GuestRusage32, MessagesSent) == 52 && offsetof(GuestRusage32, MessagesReceived) == 56 &&
              offsetof(GuestRusage32, SignalsReceived) == 60 && offsetof(GuestRusage32, VoluntaryContextSwitches) == 64 &&
              offsetof(GuestRusage32, InvoluntaryContextSwitches) == 68);

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

int CopyRlimitFromGuest(std::uint64_t Address, struct rlimit* Value) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Value)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Value));
}

int CopyRlimitToGuest(std::uint64_t Address, const struct rlimit* Value) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Value)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Value, sizeof(*Value));
}

std::uint64_t CaptureSyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

std::int32_t NarrowSigned32(std::int64_t Value) noexcept {
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
}

std::uint64_t GetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestAddress,
                          std::uint64_t GuestMaximum) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rlimit HostRlimit {};
  errno = 0;
  if (::syscall(static_cast<long>(SYS_prlimit64), 0L, static_cast<long>(Resource), 0L,
                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostRlimit)), 0L, 0L) == -1) {
    return CaptureSyscallError();
  }

  if (GuestAddress == 0 || static_cast<std::uint64_t>(GuestAddress) > std::numeric_limits<std::uintptr_t>::max() - sizeof(GuestRlimit32)) {
    return ErrorResult(EFAULT);
  }

  const GuestRlimit32 GuestRlimit {
    static_cast<std::uint32_t>(std::min<std::uint64_t>(HostRlimit.rlim_cur, GuestMaximum)),
    static_cast<std::uint32_t>(std::min<std::uint64_t>(HostRlimit.rlim_max, GuestMaximum)),
  };
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &GuestRlimit, sizeof(GuestRlimit));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

GuestRusage32 FromHost32(const struct rusage& Host) noexcept {
  return GuestRusage32 {
    {NarrowSigned32(static_cast<std::int64_t>(Host.ru_utime.tv_sec)), NarrowSigned32(static_cast<std::int64_t>(Host.ru_utime.tv_usec))},
    {NarrowSigned32(static_cast<std::int64_t>(Host.ru_stime.tv_sec)), NarrowSigned32(static_cast<std::int64_t>(Host.ru_stime.tv_usec))},
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_maxrss)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_ixrss)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_idrss)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_isrss)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_minflt)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_majflt)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_nswap)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_inblock)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_oublock)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_msgsnd)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_msgrcv)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_nsignals)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_nvcsw)),
    NarrowSigned32(static_cast<std::int64_t>(Host.ru_nivcsw)),
  };
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rlimit HostRlimit {};
  errno = 0;
  if (Wafex::HostSyscall(SYS_prlimit64, 0L, static_cast<long>(Resource), 0L,
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostRlimit))) == -1) {
    return CaptureSyscallError();
  }
  const int CopyError = CopyRlimitToGuest(GuestRlimit, &HostRlimit);
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit) {
  return GetRlimit32(Frame, Resource, GuestRlimit, std::numeric_limits<std::uint32_t>::max());
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit) {
  return GetRlimit32(Frame, Resource, GuestRlimit, 0x7FFF'FFFFU);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rlimit HostRlimit {};
  const int CopyError = CopyRlimitFromGuest(GuestRlimit, &HostRlimit);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  errno = 0;
  if (Wafex::HostSyscall(SYS_prlimit64, 0L, static_cast<long>(Resource),
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostRlimit)), 0L) == -1) {
    return CaptureSyscallError();
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (GuestRlimit == 0 || static_cast<std::uint64_t>(GuestRlimit) > std::numeric_limits<std::uintptr_t>::max() - sizeof(GuestRlimit32)) {
    return ErrorResult(EFAULT);
  }
  GuestRlimit32 CompatRlimit {};
  const int CopyError = Wasm64CopyFromUser(&CompatRlimit, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestRlimit)),
                                            sizeof(CompatRlimit));
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  struct rlimit HostRlimit {};
  HostRlimit.rlim_cur = CompatRlimit.Current == std::numeric_limits<std::uint32_t>::max() ? RLIM_INFINITY : CompatRlimit.Current;
  HostRlimit.rlim_max = CompatRlimit.Maximum == std::numeric_limits<std::uint32_t>::max() ? RLIM_INFINITY : CompatRlimit.Maximum;
  errno = 0;
  if (::syscall(static_cast<long>(SYS_prlimit64), 0L, static_cast<long>(Resource),
                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostRlimit)), 0L, 0L, 0L) == -1) {
    return CaptureSyscallError();
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPrlimit64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint32_t Resource, std::uint64_t GuestNewRlimit, std::uint64_t GuestOldRlimit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rlimit HostNewRlimit {};
  struct rlimit HostOldRlimit {};
  if (GuestNewRlimit != 0) {
    const int CopyError = CopyRlimitFromGuest(GuestNewRlimit, &HostNewRlimit);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  const auto* NewRlimit = GuestNewRlimit == 0 ? static_cast<const struct rlimit*>(nullptr) : &HostNewRlimit;
  auto* OldRlimit = GuestOldRlimit == 0 ? static_cast<struct rlimit*>(nullptr) : &HostOldRlimit;
  errno = 0;
  if (Wafex::HostSyscall(SYS_prlimit64, static_cast<long>(Pid), static_cast<long>(Resource),
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(NewRlimit)),
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(OldRlimit))) == -1) {
    return CaptureSyscallError();
  }

  if (GuestOldRlimit != 0) {
    const int CopyError = CopyRlimitToGuest(GuestOldRlimit, &HostOldRlimit);
    if (CopyError != 0) {
      // Linux applies a valid new limit before copying the old value out.
      // Preserve that state change if old_rlim is not writable.
      return ErrorResult(CopyError);
    }
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetrusage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rusage HostUsage {};
  errno = 0;
  if (::getrusage(static_cast<int>(Who), &HostUsage) == -1) {
    return CaptureSyscallError();
  }
  if (GuestOutput == 0 || GuestOutput > std::numeric_limits<std::uintptr_t>::max() - sizeof(GuestRusage64)) {
    return ErrorResult(EFAULT);
  }

  const GuestRusage64 GuestUsage {
    {static_cast<std::int64_t>(HostUsage.ru_utime.tv_sec), static_cast<std::int64_t>(HostUsage.ru_utime.tv_usec)},
    {static_cast<std::int64_t>(HostUsage.ru_stime.tv_sec), static_cast<std::int64_t>(HostUsage.ru_stime.tv_usec)},
    static_cast<std::int64_t>(HostUsage.ru_maxrss),
    static_cast<std::int64_t>(HostUsage.ru_ixrss),
    static_cast<std::int64_t>(HostUsage.ru_idrss),
    static_cast<std::int64_t>(HostUsage.ru_isrss),
    static_cast<std::int64_t>(HostUsage.ru_minflt),
    static_cast<std::int64_t>(HostUsage.ru_majflt),
    static_cast<std::int64_t>(HostUsage.ru_nswap),
    static_cast<std::int64_t>(HostUsage.ru_inblock),
    static_cast<std::int64_t>(HostUsage.ru_oublock),
    static_cast<std::int64_t>(HostUsage.ru_msgsnd),
    static_cast<std::int64_t>(HostUsage.ru_msgrcv),
    static_cast<std::int64_t>(HostUsage.ru_nsignals),
    static_cast<std::int64_t>(HostUsage.ru_nvcsw),
    static_cast<std::int64_t>(HostUsage.ru_nivcsw),
  };
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &GuestUsage, sizeof(GuestUsage));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRusage32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint32_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct rusage HostUsage {};
  errno = 0;
  if (::getrusage(static_cast<int>(Who), &HostUsage) == -1) {
    return CaptureSyscallError();
  }
  if (GuestOutput == 0 || static_cast<std::uint64_t>(GuestOutput) > std::numeric_limits<std::uintptr_t>::max() - sizeof(GuestRusage32)) {
    return ErrorResult(EFAULT);
  }

  const GuestRusage32 GuestUsage = FromHost32(HostUsage);
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &GuestUsage, sizeof(GuestUsage));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}
