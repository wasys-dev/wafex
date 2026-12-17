// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileAttributes.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include <cerrno>
#include <cstdint>
#include <linux/limits.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostResult(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

template<typename Operation>
std::uint64_t WithGuestPath(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                            Operation&& HostOperation) {
  if (Frame == nullptr || GuestPath == 0) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  // These syscall routes are raw Linux operations. The copy makes the guest
  // pathname safe for the host syscall but deliberately does not apply RootFS
  // path rewriting, including for absolute paths.
  errno = 0;
  return HostResult(HostOperation(DirFD, HostPath));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFchownat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                       std::uint32_t Owner, std::uint32_t Group, std::int32_t Flags) {
  return WithGuestPath(Frame, DirFD, GuestPath,
                       [Owner, Group, Flags](std::int32_t FD, const char* Path) {
                         return Wafex::HostSyscall(SYS_fchownat, static_cast<long>(FD),
                                                     static_cast<long>(reinterpret_cast<std::uintptr_t>(Path)),
                                                     static_cast<long>(Owner), static_cast<long>(Group), static_cast<long>(Flags));
                       });
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFchmodat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                       std::uint32_t Mode) {
  return WithGuestPath(Frame, DirFD, GuestPath, [Mode](std::int32_t FD, const char* Path) {
    return Wafex::HostSyscall(SYS_fchmodat, static_cast<long>(FD),
                              static_cast<long>(reinterpret_cast<std::uintptr_t>(Path)), static_cast<unsigned long>(Mode));
  });
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFchmodat2_64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                         std::uint32_t Mode, std::int32_t Flags) {
  return WithGuestPath(Frame, DirFD, GuestPath,
                       [Mode, Flags](std::int32_t FD, const char* Path) {
                         return Wafex::HostSyscall(SYS_fchmodat2, static_cast<long>(FD),
                                                     static_cast<long>(reinterpret_cast<std::uintptr_t>(Path)),
                                                     static_cast<unsigned long>(Mode), static_cast<long>(Flags));
                       });
}
