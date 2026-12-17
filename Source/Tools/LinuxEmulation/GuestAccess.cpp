// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestAccess.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"

#include "LinuxSyscalls/FileManagement.h"

#include <cerrno>
#include <linux/limits.h>

namespace FEX::HLE {
namespace {
uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

template<typename Operation>
uint64_t WithGuestPath(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, Operation&& HostOperation) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  const uint64_t Result = HostOperation(*Manager, HostPath);
  if (Result == static_cast<uint64_t>(-1)) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  return Result;
}
} // namespace

uint64_t WafexAccess(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, int Mode) {
  return WithGuestPath(Frame, Manager, GuestPath, [Mode](FileManager& FM, const char* HostPath) {
    return FM.Access(HostPath, Mode);
  });
}

uint64_t WafexFaccessat(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode) {
  return WithGuestPath(Frame, Manager, GuestPath, [DirFD, Mode](FileManager& FM, const char* HostPath) {
    return FM.FAccessat(DirFD, HostPath, Mode);
  });
}

uint64_t WafexFaccessat2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Mode,
                           int Flags) {
  return WithGuestPath(Frame, Manager, GuestPath, [DirFD, Mode, Flags](FileManager& FM, const char* HostPath) {
    return FM.FAccessat2(DirFD, HostPath, Mode, Flags);
  });
}
} // namespace FEX::HLE
