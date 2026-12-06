// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestXAttr.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPath.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <linux/limits.h>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
constexpr std::size_t XAttrNameCapacity = XATTR_NAME_MAX + 1;
constexpr std::size_t kStackXAttrBounceBytes = 512;

struct FreeBuffer {
  void operator()(std::byte* Buffer) const noexcept {
    std::free(Buffer);
  }
};
using BounceBuffer = std::unique_ptr<std::byte, FreeBuffer>;

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

int CopyGuestXAttrName(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestName, char* HostName) noexcept {
  const int Error = FEXWasmCopyGuestPath(Frame, GuestName, HostName, XAttrNameCapacity);
  return Error == ENAMETOOLONG ? ERANGE : Error;
}

template<typename HostOperation>
uint64_t ReadXAttr(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestOutput, uint64_t RequestedSize, std::size_t MaximumSize,
                   HostOperation&& Operation) {
  // Linux bounds both values and name lists at 64 KiB. Passing at most that
  // maximum is equivalent to the caller's larger size, without allocating an
  // attacker-controlled amount or truncating a valid result.
  const std::size_t Amount = static_cast<std::size_t>(RequestedSize < MaximumSize ? RequestedSize : MaximumSize);
  if (RequestedSize == 0) {
    errno = 0;
    const uint64_t Result = Operation(nullptr, 0);
    if (Result == static_cast<uint64_t>(-1)) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return Result <= MaximumSize ? Result : ErrorResult(EIO);
  }

  std::byte StackBuffer[kStackXAttrBounceBytes];
  BounceBuffer HeapBuffer {nullptr};
  std::byte* BufferPtr = StackBuffer;
  if (Amount > sizeof(StackBuffer)) {
    HeapBuffer.reset(static_cast<std::byte*>(std::malloc(Amount)));
    if (!HeapBuffer) {
      return ErrorResult(ENOMEM);
    }
    BufferPtr = HeapBuffer.get();
  }

  errno = 0;
  const uint64_t Result = Operation(BufferPtr, Amount);
  if (Result == static_cast<uint64_t>(-1)) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  if (Result > Amount || Result > MaximumSize) {
    return ErrorResult(EIO);
  }
  if (Result == 0) {
    return 0;
  }
  if (Result > 0 &&
      (GuestOutput == 0 || GuestOutput > UINTPTR_MAX || Result - 1 > UINTPTR_MAX - static_cast<uintptr_t>(GuestOutput) ||
       FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestOutput)), BufferPtr, static_cast<std::size_t>(Result)) != 0)) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

template<typename HostOperation>
uint64_t PathGetXAttr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                      uint64_t GuestValue, uint64_t Size, HostOperation&& Operation) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = FEXWasmCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  char HostName[XAttrNameCapacity];
  const int NameError = CopyGuestXAttrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return ErrorResult(NameError);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  return ReadXAttr(Frame, GuestValue, Size, XATTR_SIZE_MAX,
                   [&Operation, Manager, &HostPath, &HostName](void* Buffer, std::size_t Amount) {
                     return Operation(*Manager, HostPath, HostName, Buffer, Amount);
                   });
}

template<typename HostOperation>
uint64_t PathListXAttr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestList,
                       uint64_t Size, HostOperation&& Operation) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = FEXWasmCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  return ReadXAttr(Frame, GuestList, Size, XATTR_LIST_MAX,
                   [&Operation, Manager, &HostPath](void* Buffer, std::size_t Amount) {
                     return Operation(*Manager, HostPath, static_cast<char*>(Buffer), Amount);
                   });
}

template<typename HostOperation>
uint64_t FDGetXAttr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size,
                    HostOperation&& Operation) {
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

  return ReadXAttr(Frame, GuestValue, Size, XATTR_SIZE_MAX,
                   [&Operation, FD, &HostName](void* Buffer, std::size_t Amount) {
                     return Operation(FD, HostName, Buffer, Amount);
                   });
}

template<typename HostOperation>
uint64_t FDListXAttr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestList, uint64_t Size, HostOperation&& Operation) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  return ReadXAttr(Frame, GuestList, Size, XATTR_LIST_MAX,
                   [&Operation, FD](void* Buffer, std::size_t Amount) {
                     return Operation(FD, static_cast<char*>(Buffer), Amount);
                   });
}
} // namespace

uint64_t FEXWasmGetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                         uint64_t GuestValue, uint64_t Size) {
  return PathGetXAttr(Frame, Manager, GuestPath, GuestName, GuestValue, Size,
                      [](FileManager& FM, const char* Path, const char* Name, void* Value, std::size_t Amount) {
                        return FM.Getxattr(Path, Name, Value, Amount);
                      });
}

uint64_t FEXWasmLGetxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestName,
                          uint64_t GuestValue, uint64_t Size) {
  return PathGetXAttr(Frame, Manager, GuestPath, GuestName, GuestValue, Size,
                      [](FileManager& FM, const char* Path, const char* Name, void* Value, std::size_t Amount) {
                        return FM.LGetxattr(Path, Name, Value, Amount);
                      });
}

uint64_t FEXWasmFGetxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestName, uint64_t GuestValue, uint64_t Size) {
  return FDGetXAttr(Frame, FD, GuestName, GuestValue, Size,
                    [](int HostFD, const char* Name, void* Value, std::size_t Amount) {
                      return static_cast<uint64_t>(
                        FEXWasm::HostSyscall(SYS_fgetxattr, static_cast<long>(HostFD), reinterpret_cast<uintptr_t>(Name),
                                             reinterpret_cast<uintptr_t>(Value), static_cast<unsigned long>(Amount)));
                    });
}

uint64_t FEXWasmListxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestList,
                          uint64_t Size) {
  return PathListXAttr(Frame, Manager, GuestPath, GuestList, Size,
                       [](FileManager& FM, const char* Path, char* List, std::size_t Amount) { return FM.Listxattr(Path, List, Amount); });
}

uint64_t FEXWasmLListxattr(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, uint64_t GuestPath, uint64_t GuestList,
                           uint64_t Size) {
  return PathListXAttr(Frame, Manager, GuestPath, GuestList, Size,
                       [](FileManager& FM, const char* Path, char* List, std::size_t Amount) { return FM.LListxattr(Path, List, Amount); });
}

uint64_t FEXWasmFListxattr(FEXCore::Core::CpuStateFrame* Frame, int FD, uint64_t GuestList, uint64_t Size) {
  return FDListXAttr(Frame, FD, GuestList, Size,
                     [](int HostFD, char* List, std::size_t Amount) {
                       return static_cast<uint64_t>(
                         FEXWasm::HostSyscall(SYS_flistxattr, static_cast<long>(HostFD), reinterpret_cast<uintptr_t>(List),
                                              static_cast<unsigned long>(Amount)));
                     });
}
} // namespace FEX::HLE
