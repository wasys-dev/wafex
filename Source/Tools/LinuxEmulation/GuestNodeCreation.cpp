// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestNodeCreation.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <linux/limits.h>
#include <new>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

std::uint64_t HostResult(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

int CopyNodePath(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, char (&HostPath)[PATH_MAX]) {
  if (Frame == nullptr) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
}

std::uint64_t CreateNodeAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                           std::uint32_t Mode, std::uint32_t Device) {
  char HostPath[PATH_MAX];
  const int PathError = CopyNodePath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  // mknodat is a raw syscall route. Only translate the guest pointer into a
  // safe host-owned pathname; preserve the kernel's dirfd/path/flags behavior.
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mknodat, static_cast<long>(DirFD),
                                          static_cast<long>(reinterpret_cast<std::uintptr_t>(HostPath)),
                                          static_cast<unsigned long>(Mode), static_cast<unsigned long>(Device));
  return HostResult(Result);
}

dev_t LinuxDeviceToHostDevT(std::uint32_t Device) noexcept {
  // x86-64 mknod syscalls carry new_encode_dev(), not the libc dev_t
  // representation. Decode the Linux 12:20 major/minor encoding before
  // passing it to FileManager::Mknod and the host libc wrapper.
  const unsigned int Major = (Device & 0x000fff00U) >> 8;
  const unsigned int Minor = (Device & 0x000000ffU) | ((Device >> 12) & 0x000fff00U);
  return makedev(Major, Minor);
}

std::uint64_t CreateNode(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint32_t Mode,
                         std::uint32_t Device) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  char HostPath[PATH_MAX];
  const int PathError = CopyNodePath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  const auto HostDevice = static_cast<dev_t>(LinuxDeviceToHostDevT(Device));
  try {
    const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Mknod(HostPath, static_cast<mode_t>(Mode), HostDevice);
    return Result == static_cast<std::uint64_t>(-1) ? HostResult(-1) : Result;
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMknodat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                      std::uint32_t Mode, std::uint32_t Device) {
  return CreateNodeAt(Frame, DirFD, GuestPath, Mode, Device);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMknod64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint32_t Mode,
                    std::uint32_t Device) {
  return CreateNode(Frame, GuestPath, Mode, Device);
}
