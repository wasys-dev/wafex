// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMountOperations.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/mount.h>
#include <memory>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::size_t GuestPathLimit = 4096;
constexpr std::size_t FsconfigStringLimit = 256;
constexpr std::size_t FsconfigBinaryLimit = 1024 * 1024;
constexpr std::size_t GuestMountAttributeSize = 32;
constexpr std::size_t GuestPageSize = 4096;

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

#if !defined(SYS_fsconfig) || !defined(SYS_move_mount) || !defined(SYS_mount_setattr) || !defined(SYS_fcntl64)
#error "Wasm64 mount operation support requires fsconfig, move_mount, mount_setattr and fcntl64 syscalls"
#endif

struct MountAttributeWire {
  std::uint64_t AttrSet;
  std::uint64_t AttrClear;
  std::uint64_t Propagation;
  std::uint64_t UserNamespaceFD;
};
static_assert(sizeof(MountAttributeWire) == GuestMountAttributeSize);
static_assert(offsetof(MountAttributeWire, AttrSet) == 0);
static_assert(offsetof(MountAttributeWire, AttrClear) == 8);
static_assert(offsetof(MountAttributeWire, Propagation) == 16);
static_assert(offsetof(MountAttributeWire, UserNamespaceFD) == 24);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

template<typename T>
T* InvalidHostPointer() noexcept {
  return reinterpret_cast<T*>(std::numeric_limits<std::uintptr_t>::max());
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

enum class StringResult {
  Terminated,
  Fault,
  TooLong,
};

template<std::size_t Limit>
struct GuestString {
  std::array<char, Limit> Bytes {};
};

template<std::size_t Limit>
StringResult CaptureGuestString(std::uint64_t GuestAddress, GuestString<Limit>& Result) noexcept {
  for (std::size_t Index = 0; Index < Result.Bytes.size(); ++Index) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - Index ||
        !CopyFromGuest(&Result.Bytes[Index], GuestAddress + Index, sizeof(Result.Bytes[Index]))) {
      return StringResult::Fault;
    }
    if (Result.Bytes[Index] == '\0') {
      return StringResult::Terminated;
    }
  }
  return StringResult::TooLong;
}

template<typename String>
const char* CapturedPointer(StringResult Result, const String& Value) noexcept {
  return Result == StringResult::Fault ? InvalidHostPointer<const char>() : Value.Bytes.data();
}

const char* GuestPointerOrNull(std::uint64_t GuestAddress) noexcept {
  return GuestAddress == 0 ? nullptr : InvalidHostPointer<const char>();
}

const char* EmulatedPathPointer(FEX::HLE::SyscallHandler* Handler, StringResult Result, const auto& Path, bool FollowSymlink,
                                fextl::string& EmulatedPath) {
  const char* HostPath = CapturedPointer(Result, Path);
  if (Result != StringResult::Terminated || Path.Bytes[0] != '/' || Handler == nullptr) {
    return HostPath;
  }
  EmulatedPath = Handler->FM.GetEmulatedPath(Path.Bytes.data(), FollowSymlink);
  return EmulatedPath.empty() ? Path.Bytes.data() : EmulatedPath.c_str();
}

int CheckDescriptor(std::int32_t FD) noexcept {
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_fcntl64), static_cast<long>(FD), static_cast<long>(F_GETFD), 0L, 0L, 0L, 0L);
  if (Result >= 0) {
    return 0;
  }
  const int HostError = errno;
  return HostError == 0 ? EIO : HostError;
}

bool ValidFsconfigShape(std::uint32_t Command, std::uint64_t GuestKey, std::uint64_t GuestValue, std::int32_t Auxiliary) noexcept {
  switch (Command) {
  case FSCONFIG_SET_FLAG: return GuestKey != 0 && GuestValue == 0 && Auxiliary == 0;
  case FSCONFIG_SET_STRING: return GuestKey != 0 && GuestValue != 0 && Auxiliary == 0;
  case FSCONFIG_SET_BINARY:
    return GuestKey != 0 && GuestValue != 0 && Auxiliary > 0 && static_cast<std::size_t>(Auxiliary) <= FsconfigBinaryLimit;
  case FSCONFIG_SET_PATH:
  case FSCONFIG_SET_PATH_EMPTY: return GuestKey != 0 && GuestValue != 0 && (Auxiliary == AT_FDCWD || Auxiliary >= 0);
  case FSCONFIG_SET_FD: return GuestKey != 0 && GuestValue == 0 && Auxiliary >= 0;
  case FSCONFIG_CMD_CREATE:
  case FSCONFIG_CMD_CREATE_EXCL:
  case FSCONFIG_CMD_RECONFIGURE: return GuestKey == 0 && GuestValue == 0 && Auxiliary == 0;
  default: return false;
  }
}

std::uint64_t CallFsconfig(std::int32_t FD, std::uint32_t Command, const char* Key, const void* Value, std::int32_t Auxiliary) {
  errno = 0;
  return FinishSyscall(::syscall(static_cast<long>(SYS_fsconfig), static_cast<long>(FD), static_cast<unsigned long>(Command),
                                 HostAddress(Key), HostAddress(Value), static_cast<long>(Auxiliary), 0L));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFsconfig64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                       std::uint32_t Command, std::uint64_t GuestKey,
                                                                       std::uint64_t GuestValue, std::int32_t Auxiliary) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Invalid command shapes do not access user memory in the kernel. Preserve
  // the original null/non-null shape with safe host sentinels and let it select
  // the kernel's EINVAL/EOPNOTSUPP result.
  if (FD < 0 || !ValidFsconfigShape(Command, GuestKey, GuestValue, Auxiliary)) {
    return CallFsconfig(FD, Command, GuestPointerOrNull(GuestKey), GuestPointerOrNull(GuestValue), Auxiliary);
  }
  if (GuestKey == 0) {
    return CallFsconfig(FD, Command, nullptr, nullptr, Auxiliary);
  }

  GuestString<FsconfigStringLimit> Key {};
  const StringResult KeyResult = CaptureGuestString(GuestKey, Key);
  const char* HostKey = CapturedPointer(KeyResult, Key);
  if (KeyResult != StringResult::Terminated) {
    return CallFsconfig(FD, Command, HostKey, GuestPointerOrNull(GuestValue), Auxiliary);
  }

  if (Command == FSCONFIG_SET_BINARY) {
    const std::size_t BinarySize = static_cast<std::size_t>(Auxiliary);
    constexpr std::size_t kStackBinaryBytes = 512;
    std::byte StackBinary[kStackBinaryBytes];
    std::unique_ptr<std::byte, decltype(&std::free)> HeapBinary {nullptr, &std::free};
    std::byte* BinaryPtr = StackBinary;
    if (BinarySize > sizeof(StackBinary)) {
      HeapBinary.reset(static_cast<std::byte*>(std::malloc(BinarySize)));
      if (!HeapBinary) {
        // Match invalid-FD precedence where it can be checked without changing
        // filesystem-context state. OOM still precedes fscontext file-type and
        // permission validation because the syscall needs this owned blob.
        const int DescriptorError = CheckDescriptor(FD);
        return ErrorResult(DescriptorError == EBADF ? EBADF : ENOMEM);
      }
      BinaryPtr = HeapBinary.get();
    }
    if (!CopyFromGuest(BinaryPtr, GuestValue, BinarySize)) {
      return CallFsconfig(FD, Command, HostKey, InvalidHostPointer<const void>(), Auxiliary);
    }
    return CallFsconfig(FD, Command, HostKey, BinaryPtr, Auxiliary);
  }

  if (Command == FSCONFIG_SET_STRING) {
    GuestString<FsconfigStringLimit> Value {};
    const StringResult ValueResult = CaptureGuestString(GuestValue, Value);
    return CallFsconfig(FD, Command, HostKey, CapturedPointer(ValueResult, Value), Auxiliary);
  }

  if (Command == FSCONFIG_SET_PATH || Command == FSCONFIG_SET_PATH_EMPTY) {
    GuestString<GuestPathLimit> Path {};
    const StringResult PathResult = CaptureGuestString(GuestValue, Path);
    fextl::string EmulatedPath;
    const char* HostPath = EmulatedPathPointer(FEX::HLE::_SyscallHandler, PathResult, Path, true, EmulatedPath);
    return CallFsconfig(FD, Command, HostKey, HostPath, Auxiliary);
  }

  return CallFsconfig(FD, Command, HostKey, nullptr, Auxiliary);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMoveMount64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FromDirectoryFD,
                                                                        std::uint64_t GuestFromPath, std::int32_t ToDirectoryFD,
                                                                        std::uint64_t GuestToPath, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestString<GuestPathLimit> ToPath {};
  const StringResult ToResult = GuestToPath == 0 ? StringResult::Fault : CaptureGuestString(GuestToPath, ToPath);
  fextl::string EmulatedToPath;
  const bool FollowToSymlink = (Flags & MOVE_MOUNT_T_SYMLINKS) != 0;
  const char* HostToPath =
    GuestToPath == 0 ? nullptr : EmulatedPathPointer(FEX::HLE::_SyscallHandler, ToResult, ToPath, FollowToSymlink, EmulatedToPath);

  GuestString<GuestPathLimit> FromPath {};
  const StringResult FromResult = GuestFromPath == 0 ? StringResult::Fault : CaptureGuestString(GuestFromPath, FromPath);
  fextl::string EmulatedFromPath;
  const bool FollowFromSymlink = (Flags & MOVE_MOUNT_F_SYMLINKS) != 0;
  const char* HostFromPath =
    GuestFromPath == 0 ? nullptr : EmulatedPathPointer(FEX::HLE::_SyscallHandler, FromResult, FromPath, FollowFromSymlink, EmulatedFromPath);

  errno = 0;
  return FinishSyscall(::syscall(static_cast<long>(SYS_move_mount), static_cast<long>(FromDirectoryFD), HostAddress(HostFromPath),
                                 static_cast<long>(ToDirectoryFD), HostAddress(HostToPath), static_cast<unsigned long>(Flags), 0L));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMountSetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD,
                                                                           std::uint64_t GuestPath, std::uint32_t Flags,
                                                                           std::uint64_t GuestAttribute, std::uint64_t AttributeSize) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  constexpr std::uint32_t ValidFlags = AT_EMPTY_PATH | AT_RECURSIVE | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT;
  if ((Flags & ~ValidFlags) != 0) {
    return ErrorResult(EINVAL);
  }
  if (AttributeSize > GuestPageSize) {
    // The x86 guest PAGE_SIZE is 4K even when the host kernel uses 64K pages.
    return ErrorResult(E2BIG);
  }
  if (AttributeSize < GuestMountAttributeSize || GuestAttribute == 0) {
    errno = 0;
    const char* HostPath = GuestPointerOrNull(GuestPath);
    void* HostAttribute = GuestAttribute == 0 ? nullptr : InvalidHostPointer<void>();
    return FinishSyscall(::syscall(static_cast<long>(SYS_mount_setattr), static_cast<long>(DirectoryFD), HostAddress(HostPath),
                                   static_cast<unsigned long>(Flags), HostAddress(HostAttribute), static_cast<std::size_t>(AttributeSize), 0L));
  }

  alignas(8) std::array<std::byte, GuestPageSize> AttributeBytes {};
  if (!CopyFromGuest(AttributeBytes.data(), GuestAttribute, static_cast<std::size_t>(AttributeSize))) {
    const char* HostPath = GuestPointerOrNull(GuestPath);
    errno = 0;
    return FinishSyscall(
      ::syscall(static_cast<long>(SYS_mount_setattr), static_cast<long>(DirectoryFD), HostAddress(HostPath),
                static_cast<unsigned long>(Flags), HostAddress(InvalidHostPointer<void>()), static_cast<std::size_t>(AttributeSize), 0L));
  }

  MountAttributeWire Attribute {};
  std::memcpy(&Attribute, AttributeBytes.data(), sizeof(Attribute));
  const bool NoAttributeChange = Attribute.AttrSet == 0 && Attribute.AttrClear == 0 && Attribute.Propagation == 0;
  const char* HostPath = GuestPointerOrNull(GuestPath);
  fextl::string EmulatedPath;
  GuestString<GuestPathLimit> Path {};
  if (!NoAttributeChange && GuestPath != 0) {
    const StringResult PathResult = CaptureGuestString(GuestPath, Path);
    HostPath = EmulatedPathPointer(FEX::HLE::_SyscallHandler, PathResult, Path, (Flags & AT_SYMLINK_NOFOLLOW) == 0, EmulatedPath);
  }

  errno = 0;
  return FinishSyscall(
    ::syscall(static_cast<long>(SYS_mount_setattr), static_cast<long>(DirectoryFD), HostAddress(HostPath),
              static_cast<unsigned long>(Flags), HostAddress(AttributeBytes.data()), static_cast<std::size_t>(AttributeSize), 0L));
}
