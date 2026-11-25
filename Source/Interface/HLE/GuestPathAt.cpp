// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestPathAt.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPath.h"
#include "FEXWasm/HostSyscall.h"

#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <cerrno>
#include <cstdint>
#include <linux/limits.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t ResultFromHostSyscall(long Result) noexcept {
  if (Result == -1) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  return static_cast<uint64_t>(Result);
}

template<typename Operation>
uint64_t WithOnePath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, Operation&& HostOperation) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  char HostPath[PATH_MAX];
  const int PathError = FEXWasmCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  return ResultFromHostSyscall(HostOperation(HostPath));
}

template<typename Operation>
uint64_t WithTwoPaths(FEXCore::Core::CpuStateFrame* Frame, uint64_t FirstGuestPath, uint64_t SecondGuestPath,
                      Operation&& HostOperation) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  char FirstHostPath[PATH_MAX];
  char SecondHostPath[PATH_MAX];

  const int FirstPathError = FEXWasmCopyGuestPath(Frame, FirstGuestPath, FirstHostPath, sizeof(FirstHostPath));
  if (FirstPathError != 0) {
    return ErrorResult(FirstPathError);
  }
  const int SecondPathError = FEXWasmCopyGuestPath(Frame, SecondGuestPath, SecondHostPath, sizeof(SecondHostPath));
  if (SecondPathError != 0) {
    return ErrorResult(SecondPathError);
  }

  return ResultFromHostSyscall(HostOperation(FirstHostPath, SecondHostPath));
}
} // namespace

uint64_t FEXWasmMkdirat(FEXCore::Core::CpuStateFrame* Frame, int DirFD, uint64_t GuestPath, mode_t Mode) {
  return WithOnePath(Frame, GuestPath, [DirFD, Mode](const char* HostPath) {
    return FEXWasm::HostSyscall(SYS_mkdirat, static_cast<long>(DirFD), reinterpret_cast<uintptr_t>(HostPath),
                               static_cast<unsigned long>(Mode));
  });
}

uint64_t FEXWasmUnlinkat(FEXCore::Core::CpuStateFrame* Frame, int DirFD, uint64_t GuestPath, int Flags) {
  return WithOnePath(Frame, GuestPath, [DirFD, Flags](const char* HostPath) {
    return FEXWasm::HostSyscall(SYS_unlinkat, static_cast<long>(DirFD), reinterpret_cast<uintptr_t>(HostPath), static_cast<long>(Flags));
  });
}

uint64_t FEXWasmRenameat(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                         uint64_t GuestNewPath) {
  return WithTwoPaths(Frame, GuestOldPath, GuestNewPath, [OldDirFD, NewDirFD](const char* HostOldPath, const char* HostNewPath) {
    return FEXWasm::HostSyscall(SYS_renameat, static_cast<long>(OldDirFD), reinterpret_cast<uintptr_t>(HostOldPath),
                               static_cast<long>(NewDirFD), reinterpret_cast<uintptr_t>(HostNewPath));
  });
}

uint64_t FEXWasmRenameat2(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                          uint64_t GuestNewPath, unsigned int Flags) {
  return WithTwoPaths(Frame, GuestOldPath, GuestNewPath, [OldDirFD, NewDirFD, Flags](const char* HostOldPath, const char* HostNewPath) {
    return FEXWasm::HostSyscall(SYS_renameat2, static_cast<long>(OldDirFD), reinterpret_cast<uintptr_t>(HostOldPath),
                               static_cast<long>(NewDirFD), reinterpret_cast<uintptr_t>(HostNewPath), static_cast<unsigned long>(Flags));
  });
}

uint64_t FEXWasmLinkat(FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, uint64_t GuestOldPath, int NewDirFD,
                       uint64_t GuestNewPath, int Flags) {
  return WithTwoPaths(Frame, GuestOldPath, GuestNewPath, [OldDirFD, NewDirFD, Flags](const char* HostOldPath, const char* HostNewPath) {
    return FEXWasm::HostSyscall(SYS_linkat, static_cast<long>(OldDirFD), reinterpret_cast<uintptr_t>(HostOldPath),
                               static_cast<long>(NewDirFD), reinterpret_cast<uintptr_t>(HostNewPath), static_cast<long>(Flags));
  });
}

uint64_t FEXWasmSymlinkat(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestTarget, int NewDirFD, uint64_t GuestLinkPath) {
  return WithTwoPaths(Frame, GuestTarget, GuestLinkPath, [NewDirFD](const char* HostTarget, const char* HostLinkPath) {
    return FEXWasm::HostSyscall(SYS_symlinkat, reinterpret_cast<uintptr_t>(HostTarget), static_cast<long>(NewDirFD),
                               reinterpret_cast<uintptr_t>(HostLinkPath));
  });
}
} // namespace FEX::HLE
