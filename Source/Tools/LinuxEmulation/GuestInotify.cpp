// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestInotify.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstdint>
#include <linux/limits.h>
#include <new>
#include <sys/inotify.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 inotify requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 inotify requires 64-bit syscall words");

constexpr std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

std::uint64_t SyscallResult(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

long SyscallWord(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

std::uint64_t InotifyAddWatch(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestPath,
                              std::uint32_t Mask) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // user_path_at() reports EFAULT for NULL. Preserve that kernel behavior,
  // while letting the raw syscall perform its normal mask/fd checks first.
  const char* PathForSyscall = reinterpret_cast<const char*>(UINTPTR_MAX);
  char GuestPathBuffer[PATH_MAX];
  bool HaveCopiedPath = false;
  if (GuestPath == 0) {
    PathForSyscall = nullptr;
  } else {
    const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, GuestPathBuffer, sizeof(GuestPathBuffer));
    if (PathError == 0) {
      PathForSyscall = GuestPathBuffer;
      HaveCopiedPath = true;
    } else if (PathError == ENAMETOOLONG) {
      // Pass the valid, unterminated PATH_MAX-byte prefix so the kernel
      // returns ENAMETOOLONG after its mask and inotify-fd validation.
      PathForSyscall = GuestPathBuffer;
    }
  }

  try {
    fextl::string EmulatedPath;
    const bool FollowSymlink = (Mask & IN_DONT_FOLLOW) == 0;
    if (HaveCopiedPath && GuestPathBuffer[0] == '/') {
      EmulatedPath = FEX::HLE::_SyscallHandler->FM.GetEmulatedPath(GuestPathBuffer, FollowSymlink);
      if (!EmulatedPath.empty()) {
        PathForSyscall = EmulatedPath.c_str();
      }
    }

    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_inotify_add_watch, static_cast<long>(FD), SyscallWord(PathForSyscall),
                                            static_cast<long>(Mask));
    return SyscallResult(Result);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestInotifyAddWatch64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestPath,
                              std::uint32_t Mask) {
  return InotifyAddWatch(Frame, FD, GuestPath, Mask);
}
