// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestUtimens.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <linux/limits.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {
struct GuestTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 utimensat requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 timespec nanoseconds require 64-bit long");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "x86-64 timespec seconds require 64-bit time_t");
static_assert(sizeof(GuestTimespec64) == 16);
static_assert(offsetof(GuestTimespec64, Seconds) == 0);
static_assert(offsetof(GuestTimespec64, Nanoseconds) == 8);
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(sizeof(((struct timespec*)nullptr)->tv_sec) == 8);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(((struct timespec*)nullptr)->tv_nsec) == 8);
static_assert(sizeof(struct timespec) == 16);
static_assert(sizeof(GuestTimespec32) == 8);
static_assert(offsetof(GuestTimespec32, Seconds) == 0);
static_assert(offsetof(GuestTimespec32, Nanoseconds) == 4);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t RunUtimensat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                             std::uint64_t GuestTimes, std::int32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostTimes[2] {};
  const struct timespec* HostTimesPointer = nullptr;
  if (GuestTimes != 0) {
    GuestTimespec32 GuestTimesValue[2] {};
    if (GuestTimes > UINTPTR_MAX || sizeof(GuestTimesValue) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestTimes) ||
        Wasm64CopyFromUser(GuestTimesValue, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimes)), sizeof(GuestTimesValue)) != 0) {
      return ErrorResult(EFAULT);
    }

    for (std::size_t Index = 0; Index < 2; ++Index) {
      HostTimes[Index].tv_sec = GuestTimesValue[Index].Seconds;
      HostTimes[Index].tv_nsec = GuestTimesValue[Index].Nanoseconds;
    }
    HostTimesPointer = HostTimes;

    // Linux completes this no-op before inspecting flags, pathname, or dirfd.
    if (HostTimes[0].tv_nsec == UTIME_OMIT && HostTimes[1].tv_nsec == UTIME_OMIT) {
      return 0;
    }
  }

  // do_utimes validates flags before resolving any non-NULL pathname. The
  // descriptor-only NULL-path form accepts no flags at all.
  if ((Flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0 || (GuestPath == 0 && DirFD != AT_FDCWD && Flags != 0)) {
    return ErrorResult(EINVAL);
  }

  char HostPath[PATH_MAX];
  const char* HostPathPointer = nullptr;
  if (GuestPath != 0) {
    const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return ErrorResult(PathError);
    }
    HostPathPointer = HostPath;
  }

  errno = 0;
  if (Wafex::HostSyscall(SYS_utimensat, static_cast<long>(DirFD), static_cast<long>(reinterpret_cast<std::uintptr_t>(HostPathPointer)),
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(HostTimesPointer)), static_cast<long>(Flags)) != 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return 0;
}

bool CopyTimesFromGuest(std::uint64_t Address, struct timespec (&HostTimes)[2]) noexcept {
  GuestTimespec64 GuestTimes[2] {};
  if (Address == 0 || Address > UINTPTR_MAX || sizeof(GuestTimes) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(Address) ||
      Wasm64CopyFromUser(GuestTimes, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)),
                          sizeof(GuestTimes)) != 0) {
    return false;
  }

  for (std::size_t Index = 0; Index < 2; ++Index) {
    HostTimes[Index].tv_sec = static_cast<decltype(HostTimes[Index].tv_sec)>(GuestTimes[Index].Seconds);
    HostTimes[Index].tv_nsec = static_cast<decltype(HostTimes[Index].tv_nsec)>(GuestTimes[Index].Nanoseconds);
  }
  return true;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestUtimensat(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes,
  std::int32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostTimes[2] {};
  const struct timespec* HostTimesPointer = nullptr;
  if (GuestTimes != 0) {
    if (!CopyTimesFromGuest(GuestTimes, HostTimes)) {
      return ErrorResult(EFAULT);
    }
    HostTimesPointer = HostTimes;
    // Linux returns before resolving the path or checking the descriptor and
    // flags when neither timestamp is to be changed.
    if (HostTimes[0].tv_nsec == UTIME_OMIT && HostTimes[1].tv_nsec == UTIME_OMIT) {
      return 0;
    }
  }

  char HostPath[PATH_MAX];
  const char* HostPathPointer = nullptr;
  if (GuestPath != 0) {
    const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return ErrorResult(PathError);
    }
    HostPathPointer = HostPath;
  }

  errno = 0;
  if (::syscall(SYS_utimensat, static_cast<long>(DirFD), static_cast<long>(reinterpret_cast<std::uintptr_t>(HostPathPointer)),
                static_cast<long>(reinterpret_cast<std::uintptr_t>(HostTimesPointer)), static_cast<long>(Flags), 0L, 0L) != 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestUtimensat32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes,
  std::int32_t Flags) {
  return RunUtimensat32(Frame, DirFD, GuestPath, GuestTimes, Flags);
}
