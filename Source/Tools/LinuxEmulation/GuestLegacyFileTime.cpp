// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLegacyFileTime.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <linux/limits.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {
struct LinuxX64Timeval {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct LinuxX86Timeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct LinuxX86Utimbuf32 {
  std::int32_t Actime;
  std::int32_t Modtime;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 futimesat requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 syscall arguments and timespec fields are 64 bits");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "x86-64 time_t is 64 bits");
static_assert(sizeof(LinuxX64Timeval) == 16);
static_assert(offsetof(LinuxX64Timeval, Seconds) == 0);
static_assert(offsetof(LinuxX64Timeval, Microseconds) == 8);
static_assert(sizeof(struct timespec) == 16);
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(LinuxX86Timeval32) == 8);
static_assert(offsetof(LinuxX86Timeval32, Seconds) == 0);
static_assert(offsetof(LinuxX86Timeval32, Microseconds) == 4);
static_assert(sizeof(LinuxX86Utimbuf32) == 8);
static_assert(offsetof(LinuxX86Utimbuf32, Actime) == 0);
static_assert(offsetof(LinuxX86Utimbuf32, Modtime) == 4);

#if !defined(SYS_utimensat)
#error "Wasm64 futimesat compatibility requires the Linux utimensat syscall"
#endif

constexpr std::int64_t MicrosecondsPerSecond = 1'000'000;
constexpr std::int64_t NanosecondsPerMicrosecond = 1'000;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

template<typename T>
int CopyGuestTimes(std::uint64_t GuestTimes, T& Out) noexcept {
  if (GuestTimes > UINTPTR_MAX || sizeof(T) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestTimes)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(&Out, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimes)), sizeof(T));
}

std::uint64_t RunUtime32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestTimes) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostTimes[2] {};
  const struct timespec* HostTimesPointer = nullptr;
  if (GuestTimes != 0) {
    LinuxX86Utimbuf32 GuestTimesValue {};
    const int CopyError = CopyGuestTimes(GuestTimes, GuestTimesValue);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }

    HostTimes[0].tv_sec = GuestTimesValue.Actime;
    HostTimes[0].tv_nsec = 0;
    HostTimes[1].tv_sec = GuestTimesValue.Modtime;
    HostTimes[1].tv_nsec = 0;
    HostTimesPointer = HostTimes;
  }

  char HostPath[PATH_MAX];
  const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(static_cast<long>(SYS_utimensat), static_cast<long>(AT_FDCWD), HostAddress(HostPath),
                                          HostAddress(HostTimesPointer), 0L);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t RunFutimesat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                            std::uint64_t GuestTimes) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostTimes[2] {};
  const struct timespec* HostTimesPointer = nullptr;
  if (GuestTimes != 0) {
    LinuxX86Timeval32 GuestTimesValue[2] {};
    const int CopyError = CopyGuestTimes(GuestTimes, GuestTimesValue);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }

    // futimesat/utimes validate both microsecond fields before resolving the path.
    for (std::size_t Index = 0; Index < 2; ++Index) {
      const std::int32_t Microseconds = GuestTimesValue[Index].Microseconds;
      if (Microseconds < 0 || Microseconds >= MicrosecondsPerSecond) {
        return ErrorResult(EINVAL);
      }
      HostTimes[Index].tv_sec = GuestTimesValue[Index].Seconds;
      HostTimes[Index].tv_nsec = static_cast<decltype(HostTimes[Index].tv_nsec)>(Microseconds) * NanosecondsPerMicrosecond;
    }
    HostTimesPointer = HostTimes;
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
  const long Result = Wafex::HostSyscall(static_cast<long>(SYS_utimensat), static_cast<long>(DirFD), HostAddress(HostPathPointer),
                                          HostAddress(HostTimesPointer), 0L);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFutimesat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct timespec HostTimes[2] {};
  const struct timespec* HostTimesPointer = nullptr;
  if (GuestTimes != 0) {
    LinuxX64Timeval GuestTimesValue[2] {};
    const int CopyError = CopyGuestTimes(GuestTimes, GuestTimesValue);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }

    // The legacy syscall rejects negative and >=1 second microseconds before
    // resolving the pathname or looking up the file descriptor.
    for (std::size_t Index = 0; Index < 2; ++Index) {
      const std::int64_t Microseconds = GuestTimesValue[Index].Microseconds;
      if (Microseconds < 0 || Microseconds >= MicrosecondsPerSecond) {
        return ErrorResult(EINVAL);
      }
      HostTimes[Index].tv_sec = static_cast<decltype(HostTimes[Index].tv_sec)>(GuestTimesValue[Index].Seconds);
      HostTimes[Index].tv_nsec = static_cast<decltype(HostTimes[Index].tv_nsec)>(Microseconds * NanosecondsPerMicrosecond);
    }
    HostTimesPointer = HostTimes;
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
  const long Result = Wafex::HostSyscall(static_cast<long>(SYS_utimensat), static_cast<long>(DirFD), HostAddress(HostPathPointer),
                                          HostAddress(HostTimesPointer), 0L);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestUtime32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestTimes) {
  return RunUtime32(Frame, GuestPath, GuestTimes);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestUtimes32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestTimes) {
  return RunFutimesat32(Frame, AT_FDCWD, GuestPath, GuestTimes);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFutimesat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes) {
  return RunFutimesat32(Frame, DirFD, GuestPath, GuestTimes);
}
