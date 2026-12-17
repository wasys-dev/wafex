// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestXAttrWrite.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <linux/limits.h>
#include <memory>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
constexpr std::size_t XAttrNameCapacity = XATTR_NAME_MAX + 1;
constexpr std::size_t kStackXAttrWriteBytes = 512;

struct FreeBuffer {
  void operator()(std::byte* Buffer) const noexcept {
    std::free(Buffer);
  }
};
using BounceBuffer = std::unique_ptr<std::byte, FreeBuffer>;

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t HostResult(uint64_t Result) noexcept {
  if (Result == static_cast<uint64_t>(-1)) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  return Result;
}

int CopyGuestXAttrName(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestName, char* HostName) noexcept {
  const int Error = WafexCopyGuestPath(Frame, GuestName, HostName, XAttrNameCapacity);
  if (Error == ENAMETOOLONG) {
    return ERANGE;
  }
  if (Error != 0) {
    return Error;
  }
  return HostName[0] == '\0' ? ERANGE : 0;
}

bool ValidSetXAttrFlags(int Flags) noexcept {
  return (Flags & ~(XATTR_CREATE | XATTR_REPLACE)) == 0;
}

uint64_t CopyValue(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestValue, uint64_t Size, std::byte* StackValue,
                   std::size_t StackCapacity, BounceBuffer& HeapValue, const std::byte*& ValuePtr) noexcept {
  ValuePtr = nullptr;
  if (Size > XATTR_SIZE_MAX) {
    return ErrorResult(E2BIG);
  }
  if (Size == 0) {
    return 0;
  }
  if (GuestValue == 0 || GuestValue > UINTPTR_MAX || Size - 1 > UINTPTR_MAX - static_cast<uintptr_t>(GuestValue)) {
    return ErrorResult(EFAULT);
  }

  std::byte* TargetBuffer = StackValue;
  if (Size > StackCapacity) {
    HeapValue.reset(static_cast<std::byte*>(std::malloc(static_cast<std::size_t>(Size))));
    if (!HeapValue) {
      return ErrorResult(ENOMEM);
    }
    TargetBuffer = HeapValue.get();
  }
  if (Wasm64CopyFromUser(TargetBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestValue)), static_cast<std::size_t>(Size)) != 0) {
    return ErrorResult(EFAULT);
  }
  ValuePtr = TargetBuffer;
  return 0;
}

template<typename Operation>
uint64_t PathSetXAttr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                      uint64_t GuestValue, uint64_t Size, int Flags, Operation&& HostOperation) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  // Keep Linux's setxattr_copy validation order: flags, name, size, value,
  // followed by pathname lookup. No host mutation occurs before all inputs
  // have been copied successfully.
  if (!ValidSetXAttrFlags(Flags)) {
    return ErrorResult(EINVAL);
  }

  char HostName[XAttrNameCapacity];
  const int NameError = CopyGuestXAttrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return ErrorResult(NameError);
  }

  std::byte StackValue[kStackXAttrWriteBytes];
  BounceBuffer HeapValue {nullptr};
  const std::byte* ValuePtr = nullptr;
  const uint64_t CopyValueError = CopyValue(Frame, GuestValue, Size, StackValue, sizeof(StackValue), HeapValue, ValuePtr);
  if (CopyValueError != 0) {
    return CopyValueError;
  }

  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  return HostResult(HostOperation(*Manager, HostPath, HostName, ValuePtr, static_cast<std::size_t>(Size), Flags));
}

template<typename Operation>
uint64_t FDSetXAttr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size, int Flags,
                    Operation&& HostOperation) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  if (!ValidSetXAttrFlags(Flags)) {
    return ErrorResult(EINVAL);
  }

  char HostName[XAttrNameCapacity];
  const int NameError = CopyGuestXAttrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return ErrorResult(NameError);
  }

  std::byte StackValue[kStackXAttrWriteBytes];
  BounceBuffer HeapValue {nullptr};
  const std::byte* ValuePtr = nullptr;
  const uint64_t CopyValueError = CopyValue(Frame, GuestValue, Size, StackValue, sizeof(StackValue), HeapValue, ValuePtr);
  if (CopyValueError != 0) {
    return CopyValueError;
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  errno = 0;
  return HostResult(HostOperation(FD, HostName, ValuePtr, static_cast<std::size_t>(Size), Flags));
}

template<typename Operation>
uint64_t PathRemoveXAttr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         Operation&& HostOperation) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  char HostName[XAttrNameCapacity];
  const int NameError = CopyGuestXAttrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return ErrorResult(NameError);
  }

  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  return HostResult(HostOperation(*Manager, HostPath, HostName));
}

template<typename Operation>
uint64_t FDRemoveXAttr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, Operation&& HostOperation) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  char HostName[XAttrNameCapacity];
  const int NameError = CopyGuestXAttrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return ErrorResult(NameError);
  }

  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  errno = 0;
  return HostResult(HostOperation(FD, HostName));
}
} // namespace

uint64_t WafexSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         uint64_t GuestValue, uint64_t Size, int Flags) {
  return PathSetXAttr(Frame, Manager, GuestPath, GuestName, GuestValue, Size, Flags,
                      [](FileManager& FM, const char* Path, const char* Name, const void* Value, std::size_t Amount, int XAttrFlags) {
                        return FM.Setxattr(Path, Name, Value, Amount, XAttrFlags);
                      });
}

uint64_t WafexLSetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                          uint64_t GuestValue, uint64_t Size, int Flags) {
  return PathSetXAttr(Frame, Manager, GuestPath, GuestName, GuestValue, Size, Flags,
                      [](FileManager& FM, const char* Path, const char* Name, const void* Value, std::size_t Amount, int XAttrFlags) {
                        return FM.LSetxattr(Path, Name, Value, Amount, XAttrFlags);
                      });
}

uint64_t WafexFSetxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size, int Flags) {
  return FDSetXAttr(Frame, FD, GuestName, GuestValue, Size, Flags,
                    [](int HostFD, const char* Name, const void* Value, std::size_t Amount, int XAttrFlags) {
                      return static_cast<uint64_t>(
                        Wafex::HostSyscall(SYS_fsetxattr, static_cast<long>(HostFD), reinterpret_cast<uintptr_t>(Name),
                                             reinterpret_cast<uintptr_t>(Value), static_cast<unsigned long>(Amount),
                                             static_cast<unsigned long>(static_cast<unsigned int>(XAttrFlags))));
                    });
}

uint64_t WafexRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName) {
  return PathRemoveXAttr(Frame, Manager, GuestPath, GuestName,
                         [](FileManager& FM, const char* Path, const char* Name) { return FM.Removexattr(Path, Name); });
}

uint64_t WafexLRemovexattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName) {
  return PathRemoveXAttr(Frame, Manager, GuestPath, GuestName,
                         [](FileManager& FM, const char* Path, const char* Name) { return FM.LRemovexattr(Path, Name); });
}

uint64_t WafexFRemovexattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName) {
  return FDRemoveXAttr(Frame, FD, GuestName, [](int HostFD, const char* Name) {
    return static_cast<uint64_t>(Wafex::HostSyscall(SYS_fremovexattr, static_cast<long>(HostFD), reinterpret_cast<uintptr_t>(Name)));
  });
}
} // namespace FEX::HLE
