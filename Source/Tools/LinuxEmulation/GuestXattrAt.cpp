// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestXattrAt.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestIOBounce.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <linux/limits.h>
#include <memory>
#include <sys/syscall.h>
#include <sys/xattr.h>

namespace FEX::HLE {
namespace {
  constexpr uint64_t GuestPageSize = 4096;
  constexpr std::size_t XattrArgsSize = 16;
  constexpr std::size_t XattrBufferLimit = 64 * 1024;
  constexpr std::size_t XattrNameCapacity = XATTR_NAME_MAX + 1;
  constexpr uint32_t AtFlagsMask = AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH;

  using XattrArgs = FileManager::xattr_args;
  static_assert(sizeof(XattrArgs) == XattrArgsSize);
  static_assert(offsetof(XattrArgs, value) == 0);
  static_assert(offsetof(XattrArgs, size) == 8);
  static_assert(offsetof(XattrArgs, flags) == 12);

  uint64_t ErrorResult(int Error) noexcept {
    return static_cast<uint64_t>(-static_cast<int64_t>(Error));
  }

  uint64_t HostResult(uint64_t Result) noexcept {
    if (Result == static_cast<uint64_t>(-1)) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return Result;
  }

  uint64_t RawResult(long Result) noexcept {
    if (Result == -1) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return static_cast<uint64_t>(Result);
  }

  bool ValidUserRange(uint64_t Address, std::size_t Size) noexcept {
    if (Size == 0) {
      return true;
    }
    if (Address == 0 || Address > UINTPTR_MAX) {
      return false;
    }
    return Size - 1 <= UINTPTR_MAX - static_cast<uintptr_t>(Address);
  }

  int CopyGuestBytes(uint64_t Address, void* Destination, std::size_t Size) noexcept {
    if (!ValidUserRange(Address, Size)) {
      return EFAULT;
    }
    if (Size == 0) {
      return 0;
    }
    if (Wasm64CopyFromUser(Destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Size) != 0) {
      return EFAULT;
    }
    return 0;
  }

  int CopyToGuest(uint64_t Address, const void* Source, std::size_t Size) noexcept {
    if (!ValidUserRange(Address, Size)) {
      return EFAULT;
    }
    if (Size == 0) {
      return 0;
    }
    if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Address)), Source, Size) != 0) {
      return EFAULT;
    }
    return 0;
  }

  // Linux checks the unknown suffix before copying the known prefix.
  int CopyXattrArgs(uint64_t GuestArgs, uint64_t UserSize, XattrArgs& Args) noexcept {
    if (UserSize < XattrArgsSize) {
      return EINVAL;
    }
    if (UserSize > GuestPageSize) {
      return E2BIG;
    }

    for (uint64_t Offset = XattrArgsSize; Offset < UserSize; ++Offset) {
      if (Offset > UINT64_MAX - GuestArgs) {
        return EFAULT;
      }
      std::byte Value {};
      const int Error = CopyGuestBytes(GuestArgs + Offset, &Value, sizeof(Value));
      if (Error != 0) {
        return Error;
      }
      if (Value != std::byte {}) {
        return E2BIG;
      }
    }

    return CopyGuestBytes(GuestArgs, &Args, sizeof(Args));
  }

  int CopyXattrName(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestName, char* HostName) noexcept {
    const int Error = WafexCopyGuestPath(Frame, GuestName, HostName, XattrNameCapacity);
    if (Error == ENAMETOOLONG) {
      return ERANGE;
    }
    if (Error != 0) {
      return Error;
    }
    return HostName[0] == '\0' ? ERANGE : 0;
  }

  uint64_t CopyXattrValue(uint64_t GuestValue, uint32_t Size, std::byte* StackBuffer, std::size_t StackCapacity,
                          GuestIOBounceBuffer& HeapValue, std::byte*& OutValue) noexcept {
    if (Size > XATTR_SIZE_MAX) {
      return ErrorResult(E2BIG);
    }
    if (Size == 0) {
      OutValue = nullptr;
      return 0;
    }
    if (!ValidUserRange(GuestValue, Size)) {
      return ErrorResult(EFAULT);
    }

    OutValue = SelectGuestIOBounceBuffer(Size, nullptr, StackBuffer, StackCapacity, HeapValue);
    if (!OutValue) {
      return ErrorResult(ENOMEM);
    }
    if (Wasm64CopyFromUser(OutValue, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestValue)), Size) != 0) {
      return ErrorResult(EFAULT);
    }
    return 0;
  }

  uint64_t CopyXattrResult(uint64_t GuestOutput, uint64_t Result, std::size_t Capacity, const std::byte* Buffer) noexcept {
    if (Result > Capacity) {
      return ErrorResult(EIO);
    }
    if (Result == 0) {
      return 0;
    }
    const int Error = CopyToGuest(GuestOutput, Buffer, static_cast<std::size_t>(Result));
    return Error == 0 ? Result : ErrorResult(Error);
  }

  unsigned long FaultPointer() noexcept {
    return static_cast<unsigned long>(UINTPTR_MAX);
  }

  unsigned long HostPointer(const void* Pointer) noexcept {
    return static_cast<unsigned long>(reinterpret_cast<uintptr_t>(Pointer));
  }

  unsigned long RawPathPointer(uint64_t GuestPath) noexcept {
    return GuestPath == 0 ? 0UL : FaultPointer();
  }

  unsigned long RawNamePointer(int NameError, const char* HostName) noexcept {
    if (NameError == ERANGE) {
      // The copied buffer is either empty or contains XATTR_NAME_MAX + 1
      // non-NUL bytes, matching import_xattr_name's two ERANGE cases.
      return HostPointer(HostName);
    }
    return FaultPointer();
  }

  unsigned long RawPathCopyFailurePointer(int PathError, const char* HostPath) noexcept {
    if (PathError == ENAMETOOLONG) {
      // HostPath contains PATH_MAX copied non-NUL bytes, so the kernel reports
      // the same overlong-path error without receiving a guest address.
      return HostPointer(HostPath);
    }
    return FaultPointer();
  }

  uint64_t RawSetxattrAt(int32_t DFD, unsigned long Path, uint32_t AtFlags, unsigned long Name, XattrArgs* Args) noexcept {
    errno = 0;
    const long Result = ::syscall(SYS_setxattrat, static_cast<long>(DFD), Path, static_cast<unsigned long>(AtFlags), Name,
                                  HostPointer(Args), static_cast<unsigned long>(sizeof(XattrArgs)));
    return RawResult(Result);
  }

  uint64_t RawGetxattrAt(int32_t DFD, unsigned long Path, uint32_t AtFlags, unsigned long Name, XattrArgs* Args) noexcept {
    errno = 0;
    const long Result = ::syscall(SYS_getxattrat, static_cast<long>(DFD), Path, static_cast<unsigned long>(AtFlags), Name,
                                  HostPointer(Args), static_cast<unsigned long>(sizeof(XattrArgs)));
    return RawResult(Result);
  }

  uint64_t RawListxattrAt(int32_t DFD, unsigned long Path, uint32_t AtFlags, unsigned long List, uint64_t Size) noexcept {
    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_listxattrat, static_cast<long>(DFD), Path, static_cast<unsigned long>(AtFlags), List,
                                            static_cast<unsigned long>(Size));
    return RawResult(Result);
  }

  uint64_t RawRemovexattrAt(int32_t DFD, unsigned long Path, uint32_t AtFlags, unsigned long Name) noexcept {
    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_removexattrat, static_cast<long>(DFD), Path, static_cast<unsigned long>(AtFlags), Name);
    return RawResult(Result);
  }

  bool ValidAtFlags(uint32_t AtFlags) noexcept {
    return (AtFlags & ~AtFlagsMask) == 0;
  }

} // namespace

uint64_t WafexSetxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                           uint64_t GuestName, uint64_t GuestArgs, uint64_t UserSize) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  XattrArgs Args {};
  const int ArgsError = CopyXattrArgs(GuestArgs, UserSize, Args);
  if (ArgsError != 0) {
    return ErrorResult(ArgsError);
  }
  if (!ValidAtFlags(AtFlags)) {
    return ErrorResult(EINVAL);
  }
  if ((Args.flags & ~(XATTR_CREATE | XATTR_REPLACE)) != 0) {
    return ErrorResult(EINVAL);
  }

  char HostName[XattrNameCapacity] {};
  const int NameError = CopyXattrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    XattrArgs HostArgs = Args;
    HostArgs.value = FaultPointer();
    return RawSetxattrAt(DFD, RawPathPointer(GuestPath), AtFlags, RawNamePointer(NameError, HostName), &HostArgs);
  }
  if (Args.size > XATTR_SIZE_MAX) {
    return ErrorResult(E2BIG);
  }

  std::byte StackValue[kGuestIOStackBounceSize];
  GuestIOBounceBuffer HeapValue {nullptr};
  std::byte* Value = nullptr;
  const uint64_t ValueError = CopyXattrValue(Args.value, Args.size, StackValue, sizeof(StackValue), HeapValue, Value);
  if (ValueError != 0) {
    return ValueError;
  }

  XattrArgs HostArgs = Args;
  HostArgs.value = Args.size == 0 ? 0 : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Value));
  char HostPath[PATH_MAX];
  if (GuestPath != 0) {
    const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return RawSetxattrAt(DFD, RawPathCopyFailurePointer(PathError, HostPath), AtFlags, HostPointer(HostName), &HostArgs);
    }
  }

  errno = 0;
  return HostResult(Manager->SetxattrAt(DFD, GuestPath == 0 ? nullptr : HostPath, AtFlags, HostName, &HostArgs, sizeof(HostArgs)));
}

uint64_t WafexGetxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                           uint64_t GuestName, uint64_t GuestArgs, uint64_t UserSize) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  XattrArgs Args {};
  const int ArgsError = CopyXattrArgs(GuestArgs, UserSize, Args);
  if (ArgsError != 0) {
    return ErrorResult(ArgsError);
  }
  if (Args.flags != 0) {
    return ErrorResult(EINVAL);
  }
  if (!ValidAtFlags(AtFlags)) {
    return ErrorResult(EINVAL);
  }

  char HostName[XattrNameCapacity] {};
  const int NameError = CopyXattrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    XattrArgs HostArgs {};
    HostArgs.value = FaultPointer();
    HostArgs.size = Args.size;
    return RawGetxattrAt(DFD, RawPathPointer(GuestPath), AtFlags, RawNamePointer(NameError, HostName), &HostArgs);
  }

  const std::size_t Amount = Args.size < XattrBufferLimit ? Args.size : XattrBufferLimit;
  std::byte DummyValue {};
  std::byte StackValue[kGuestIOStackBounceSize];
  GuestIOBounceBuffer HeapValue {nullptr};
  std::byte* Value = nullptr;
  if (Amount != 0) {
    Value = SelectGuestIOBounceBuffer(Amount, &DummyValue, StackValue, sizeof(StackValue), HeapValue);
    if (!Value) {
      return ErrorResult(ENOMEM);
    }
  }

  XattrArgs HostArgs = Args;
  HostArgs.value = Amount == 0 ? 0 : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Value));
  char HostPath[PATH_MAX];
  if (GuestPath != 0) {
    const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return RawGetxattrAt(DFD, RawPathCopyFailurePointer(PathError, HostPath), AtFlags, HostPointer(HostName), &HostArgs);
    }
  }

  errno = 0;
  const uint64_t Result =
    HostResult(Manager->GetxattrAt(DFD, GuestPath == 0 ? nullptr : HostPath, AtFlags, HostName, &HostArgs, sizeof(HostArgs)));
  if (Result > static_cast<uint64_t>(INT64_MAX)) {
    return Result;
  }
  if (Amount == 0) {
    return Result;
  }
  return CopyXattrResult(Args.value, Result, Amount, Value);
}

uint64_t WafexListxattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                            uint64_t GuestList, uint64_t Size) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  if (!ValidAtFlags(AtFlags)) {
    return ErrorResult(EINVAL);
  }

  const std::size_t Amount = Size < XattrBufferLimit ? static_cast<std::size_t>(Size) : XattrBufferLimit;
  std::byte DummyList {};
  std::byte StackList[kGuestIOStackBounceSize];
  GuestIOBounceBuffer HeapList {nullptr};
  std::byte* List = nullptr;
  if (Amount != 0) {
    List = SelectGuestIOBounceBuffer(Amount, &DummyList, StackList, sizeof(StackList), HeapList);
    if (!List) {
      return ErrorResult(ENOMEM);
    }
  }

  char HostPath[PATH_MAX];
  if (GuestPath != 0) {
    const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return RawListxattrAt(DFD, RawPathCopyFailurePointer(PathError, HostPath), AtFlags, Amount == 0 ? 0UL : HostPointer(List), Amount);
    }
  }

  errno = 0;
  const uint64_t Result = HostResult(Manager->ListxattrAt(DFD, GuestPath == 0 ? nullptr : HostPath, AtFlags,
                                                          Amount == 0 ? nullptr : reinterpret_cast<char*>(List), Amount));
  if (Result > static_cast<uint64_t>(INT64_MAX)) {
    return Result;
  }
  if (Amount == 0) {
    return Result;
  }
  return CopyXattrResult(GuestList, Result, Amount, List);
}

uint64_t WafexRemovexattrAt(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int32_t DFD, uint64_t GuestPath, uint32_t AtFlags,
                              uint64_t GuestName) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  if (!ValidAtFlags(AtFlags)) {
    return ErrorResult(EINVAL);
  }

  char HostName[XattrNameCapacity] {};
  const int NameError = CopyXattrName(Frame, GuestName, HostName);
  if (NameError != 0) {
    return RawRemovexattrAt(DFD, RawPathPointer(GuestPath), AtFlags, RawNamePointer(NameError, HostName));
  }

  char HostPath[PATH_MAX];
  if (GuestPath != 0) {
    const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return RawRemovexattrAt(DFD, RawPathCopyFailurePointer(PathError, HostPath), AtFlags, HostPointer(HostName));
    }
  }

  errno = 0;
  return HostResult(Manager->RemovexattrAt(DFD, GuestPath == 0 ? nullptr : HostPath, AtFlags, HostName));
}
} // namespace FEX::HLE
