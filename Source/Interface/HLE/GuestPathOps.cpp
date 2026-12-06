// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestPathOps.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPath.h"

#include <cerrno>
#include <cstdint>
#include <linux/limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t ResultFromHostCall(int Result) noexcept {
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
  if (HostPath[0] == '\0') {
    return ErrorResult(ENOENT);
  }

  errno = 0;
  return ResultFromHostCall(HostOperation(HostPath));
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
  if (FirstHostPath[0] == '\0' || SecondHostPath[0] == '\0') {
    return ErrorResult(ENOENT);
  }

  errno = 0;
  return ResultFromHostCall(HostOperation(FirstHostPath, SecondHostPath));
}
} // namespace

uint64_t FEXWasmRenamePath(FEXCore::Core::CpuStateFrame* Frame, uint64_t OldPath, uint64_t NewPath) {
  return WithTwoPaths(Frame, OldPath, NewPath, [](const char* HostOldPath, const char* HostNewPath) {
    return ::rename(HostOldPath, HostNewPath);
  });
}

uint64_t FEXWasmMkdirPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path, mode_t Mode) {
  return WithOnePath(Frame, Path, [Mode](const char* HostPath) { return ::mkdir(HostPath, Mode); });
}

uint64_t FEXWasmRmdirPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path) {
  return WithOnePath(Frame, Path, [](const char* HostPath) { return ::rmdir(HostPath); });
}

uint64_t FEXWasmLinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t OldPath, uint64_t NewPath) {
  return WithTwoPaths(Frame, OldPath, NewPath, [](const char* HostOldPath, const char* HostNewPath) {
    return ::link(HostOldPath, HostNewPath);
  });
}

uint64_t FEXWasmUnlinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path) {
  return WithOnePath(Frame, Path, [](const char* HostPath) { return ::unlink(HostPath); });
}

uint64_t FEXWasmSymlinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Target, uint64_t LinkPath) {
  return WithTwoPaths(Frame, Target, LinkPath, [](const char* HostTarget, const char* HostLinkPath) {
    return ::symlink(HostTarget, HostLinkPath);
  });
}

uint64_t FEXWasmChmodPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path, mode_t Mode) {
  return WithOnePath(Frame, Path, [Mode](const char* HostPath) { return ::chmod(HostPath, Mode); });
}
} // namespace FEX::HLE
