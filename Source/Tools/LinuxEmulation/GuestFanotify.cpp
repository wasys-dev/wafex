// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFanotify.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstdint>
#include <linux/limits.h>
#include <new>
#include <sys/fanotify.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 fanotify requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 fanotify requires 64-bit syscall words");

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

std::uint64_t FanotifyMark(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Flags,
                           std::uint64_t Mask, std::int32_t DirFD, std::uint64_t GuestPath) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const char* PathForSyscall = nullptr;
  char GuestPathBuffer[PATH_MAX];
  bool HaveCopiedPath = false;
  if (GuestPath != 0) {
    // Do not return a guest-copy fault here. fanotify_mark validates flags,
    // mask, the fanotify fd, and some capabilities before it looks up path.
    // A bad host pointer lets that syscall retain the kernel's error order.
    PathForSyscall = reinterpret_cast<const char*>(UINTPTR_MAX);
    const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, GuestPathBuffer, sizeof(GuestPathBuffer));
    if (PathError == 0) {
      PathForSyscall = GuestPathBuffer;
      HaveCopiedPath = true;
    } else if (PathError == ENAMETOOLONG) {
      // The full PATH_MAX bytes are valid guest input but lack a terminator.
      // Pass that owned prefix so getname() reports ENAMETOOLONG after the
      // syscall's earlier validation, rather than turning it into EFAULT.
      PathForSyscall = GuestPathBuffer;
    }
  }

  try {
    fextl::string EmulatedPath;
    const bool FollowSymlink = (Flags & FAN_MARK_DONT_FOLLOW) == 0;
    if (HaveCopiedPath && GuestPathBuffer[0] == '/') {
      EmulatedPath = FEX::HLE::_SyscallHandler->FM.GetEmulatedPath(GuestPathBuffer, FollowSymlink);
      if (!EmulatedPath.empty()) {
        PathForSyscall = EmulatedPath.c_str();
      }
    }

    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_fanotify_mark, static_cast<long>(FD), static_cast<long>(Flags),
                                            static_cast<long>(Mask), static_cast<long>(DirFD), SyscallWord(PathForSyscall));
    return SyscallResult(Result);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFanotifyMark64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Flags,
                           std::uint64_t Mask, std::int32_t DirFD, std::uint64_t GuestPath) {
  return FanotifyMark(Frame, FD, Flags, Mask, DirFD, GuestPath);
}
