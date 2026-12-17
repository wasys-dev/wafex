// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileHandle.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <linux/limits.h>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// Linux's pinned x86-64 file_handle ABI is {u32 bytes, s32 type, u8 data[]};
// fs/fhandle.c caps data at MAX_HANDLE_SZ (128).
constexpr std::size_t LinuxMaxHandleSize = 128;
constexpr std::size_t LinuxFileHandleHeaderSize = 8;
constexpr std::uint32_t LinuxAtHandleMntIDUnique = 0x001;
constexpr std::uint32_t LinuxFileIDUserFlagsMask = 0xffff0000;
constexpr std::uint32_t LinuxFileIDValidUserFlags = 0x00030000;
constexpr std::int32_t UnwrittenHandleType = std::numeric_limits<std::int32_t>::min();
constexpr std::uint32_t GuestWordBits64 = 64;
constexpr std::uint32_t GuestWordBits32 = 32;
constexpr std::uint64_t GuestAddressLimit32 = std::uint64_t {1} << 32;

struct LinuxFileHandle {
  std::uint32_t Bytes;
  std::int32_t Type;
  std::array<std::uint8_t, LinuxMaxHandleSize> Data;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 file handles require 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::uint64_t), "Linux64 syscall words must be 64 bits");
static_assert(sizeof(LinuxFileHandle) == LinuxFileHandleHeaderSize + LinuxMaxHandleSize);
static_assert(offsetof(LinuxFileHandle, Bytes) == 0);
static_assert(offsetof(LinuxFileHandle, Type) == 4);
static_assert(offsetof(LinuxFileHandle, Data) == LinuxFileHandleHeaderSize);

#if !defined(SYS_name_to_handle_at)
#error "Wasm64 file-handle support requires the Linux name_to_handle_at syscall"
#endif
#if !defined(SYS_open_by_handle_at)
#error "Wasm64 file-handle support requires the Linux open_by_handle_at syscall"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool IsGuestRangeValid(std::uint64_t GuestAddress, std::size_t Size, std::uint32_t GuestWordBits) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0) {
    return false;
  }
  if (GuestWordBits == GuestWordBits32) {
    return GuestAddress < GuestAddressLimit32 && Size <= GuestAddressLimit32 - GuestAddress;
  }
  return GuestAddress <= std::numeric_limits<std::uint64_t>::max() - (Size - 1);
}

int CopyFromGuest(std::uint64_t GuestAddress, void* HostBuffer, std::size_t Size, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  if (!IsGuestRangeValid(GuestAddress, Size, GuestWordBits)) {
    return EFAULT;
  }
  if (Size != 0 && GuestAddress > std::numeric_limits<std::uint64_t>::max() - (Size - 1)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size);
}

int CopyToGuest(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  if (!IsGuestRangeValid(GuestAddress, Size, GuestWordBits)) {
    return EFAULT;
  }
  if (Size != 0 && GuestAddress > std::numeric_limits<std::uint64_t>::max() - (Size - 1)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostBuffer, Size);
}

enum class PathCopyState {
  Ready,
  Fault,
  TooLong,
};

PathCopyState CopyPath(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, char (&HostPath)[PATH_MAX], std::uint32_t GuestWordBits) noexcept {
  int Error {};
  if (GuestWordBits == GuestWordBits32) {
    Error = ENAMETOOLONG;
    for (std::size_t Offset = 0; Offset < sizeof(HostPath); ++Offset) {
      if (Offset > std::numeric_limits<std::uint64_t>::max() - GuestPath || !IsGuestRangeValid(GuestPath, Offset + 1, GuestWordBits)) {
        Error = EFAULT;
        break;
      }
      char Value {};
      Error = CopyFromGuest(GuestPath + Offset, &Value, sizeof(Value), GuestWordBits);
      if (Error != 0) {
        break;
      }
      HostPath[Offset] = Value;
      if (Value == '\0') {
        Error = 0;
        break;
      }
      // A successful byte copy does not terminate the pathname. Keep the
      // bounded scan in the too-long state until a NUL is actually found.
      Error = ENAMETOOLONG;
    }
  } else {
    Error = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  }
  if (Error == 0) {
    return PathCopyState::Ready;
  }
  if (Error == ENAMETOOLONG) {
    // Let the kernel's getname path return ENAMETOOLONG after flag validation.
    std::memset(HostPath, 'x', sizeof(HostPath));
    return PathCopyState::TooLong;
  }
  return PathCopyState::Fault;
}

bool IsValidKernelFileHandleType(std::int32_t Type) noexcept {
  if (Type < 0) {
    return false;
  }
  const std::uint32_t UserFlags = static_cast<std::uint32_t>(Type) & LinuxFileIDUserFlagsMask;
  return (UserFlags & ~LinuxFileIDValidUserFlags) == 0;
}
} // namespace

std::uint64_t NameToHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestHandle,
                             std::uint64_t GuestMountID, std::int32_t Flags, std::uint32_t GuestWordBits) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  const PathCopyState PathState = CopyPath(Frame, GuestPath, HostPath, GuestWordBits);
  const char* HostPathPointer = HostPath;
  if (PathState == PathCopyState::Fault) {
    HostPathPointer = reinterpret_cast<const char*>(std::numeric_limits<std::uintptr_t>::max());
  }

  LinuxFileHandle HostHandle {};
  LinuxFileHandle* HostHandlePointer = &HostHandle;
  std::uint32_t GuestCapacity {};
  std::array<std::uint32_t, 2> GuestHeader {};
  const int HeaderError = CopyFromGuest(GuestHandle, GuestHeader.data(), sizeof(GuestHeader), GuestWordBits);
  if (HeaderError == 0) {
    GuestCapacity = GuestHeader[0];
    HostHandle.Bytes = GuestCapacity;
    // name_to_handle_at ignores the input handle_type; a sentinel lets us
    // recognize exactly when the kernel generated output fields.
    HostHandle.Type = UnwrittenHandleType;
  } else {
    HostHandlePointer = reinterpret_cast<LinuxFileHandle*>(std::numeric_limits<std::uintptr_t>::max());
  }

  std::uint64_t UniqueMountID {};
  std::int32_t MountID {};
  const bool WantsUniqueMountID = (static_cast<std::uint32_t>(Flags) & LinuxAtHandleMntIDUnique) != 0;

  const char* MappedPathPointer = HostPathPointer;
  fextl::string MappedPath;
  if (PathState == PathCopyState::Ready && HostPath[0] == '/' && FEX::HLE::_SyscallHandler != nullptr) {
    MappedPath = FEX::HLE::_SyscallHandler->FM.GetEmulatedPath(HostPath, (Flags & AT_SYMLINK_FOLLOW) != 0);
    if (!MappedPath.empty()) {
      MappedPathPointer = MappedPath.c_str();
    }
  }

  errno = 0;
  const long RawResult = Wafex::HostSyscall(
    static_cast<long>(SYS_name_to_handle_at), static_cast<long>(DirFD), HostAddress(MappedPathPointer), HostAddress(HostHandlePointer),
    HostAddress(WantsUniqueMountID ? static_cast<void*>(&UniqueMountID) : static_cast<void*>(&MountID)), static_cast<long>(Flags));
  const int RawError = RawResult == -1 ? (errno != 0 ? errno : EIO) : 0;

  // do_sys_name_to_handle writes handle_type only after a filesystem encodes
  // a handle. It also writes this header for non-EFAULT encode errors, so do
  // not special-case EOVERFLOW as the only output-producing error.
  const bool KernelProducedOutput = HeaderError == 0 && HostHandle.Type != UnwrittenHandleType;
  if (KernelProducedOutput) {
    const int MountCopyError = WantsUniqueMountID ? CopyToGuest(GuestMountID, &UniqueMountID, sizeof(UniqueMountID), GuestWordBits) :
                                                    CopyToGuest(GuestMountID, &MountID, sizeof(MountID), GuestWordBits);
    if (MountCopyError != 0) {
      return ErrorResult(MountCopyError);
    }

    const int HeaderCopyError = CopyToGuest(GuestHandle, &HostHandle, LinuxFileHandleHeaderSize, GuestWordBits);
    if (HeaderCopyError != 0) {
      return ErrorResult(HeaderCopyError);
    }

    if (RawError == 0) {
      if (HostHandle.Bytes > LinuxMaxHandleSize || HostHandle.Bytes > GuestCapacity) {
        return ErrorResult(EIO);
      }
      if (HostHandle.Bytes != 0) {
        if (GuestHandle > std::numeric_limits<std::uint64_t>::max() - LinuxFileHandleHeaderSize) {
          return ErrorResult(EFAULT);
        }
        const int DataCopyError = CopyToGuest(GuestHandle + LinuxFileHandleHeaderSize, HostHandle.Data.data(), HostHandle.Bytes, GuestWordBits);
        if (DataCopyError != 0) {
          return ErrorResult(DataCopyError);
        }
      }
    }
  }

  return RawError == 0 ? static_cast<std::uint64_t>(RawResult) : ErrorResult(RawError);
}

std::uint64_t OpenByHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MountDirFD, std::uint64_t GuestHandle, std::int32_t Flags,
                             std::uint32_t GuestWordBits) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  LinuxFileHandle HostHandle {};
  LinuxFileHandle* HostHandlePointer = &HostHandle;
  const int HeaderError = CopyFromGuest(GuestHandle, &HostHandle, LinuxFileHandleHeaderSize, GuestWordBits);
  if (HeaderError != 0) {
    HostHandlePointer = reinterpret_cast<LinuxFileHandle*>(std::numeric_limits<std::uintptr_t>::max());
  } else if (HostHandle.Bytes != 0 && HostHandle.Bytes <= LinuxMaxHandleSize && IsValidKernelFileHandleType(HostHandle.Type)) {
    if (GuestHandle > std::numeric_limits<std::uint64_t>::max() - LinuxFileHandleHeaderSize) {
      return ErrorResult(EFAULT);
    }
    const int DataError = CopyFromGuest(GuestHandle + LinuxFileHandleHeaderSize, HostHandle.Data.data(), HostHandle.Bytes, GuestWordBits);
    if (DataError != 0) {
      // Linux checks the mount fd and decode permission before copying the
      // variable body. This owned-copy adapter reports EFAULT here; it does
      // not emulate that rare error-priority path.
      return ErrorResult(DataError);
    }
  }

  errno = 0;
  const long RawResult = Wafex::HostSyscall(static_cast<long>(SYS_open_by_handle_at), static_cast<long>(MountDirFD),
                                             HostAddress(HostHandlePointer), static_cast<long>(Flags));
  if (RawResult == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(RawResult);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestNameToHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                                                           std::uint64_t GuestPath, std::uint64_t GuestHandle,
                                                                           std::uint64_t GuestMountID, std::int32_t Flags) {
  return NameToHandleAt(Frame, DirFD, GuestPath, GuestHandle, GuestMountID, Flags, GuestWordBits64);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOpenByHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MountDirFD, std::uint64_t GuestHandle, std::int32_t Flags) {
  return OpenByHandleAt(Frame, MountDirFD, GuestHandle, Flags, GuestWordBits64);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestNameToHandleAt32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                                                             std::uint32_t GuestPath, std::uint32_t GuestHandle,
                                                                             std::uint32_t GuestMountID, std::int32_t Flags) {
  return NameToHandleAt(Frame, DirFD, GuestPath, GuestHandle, GuestMountID, Flags, GuestWordBits32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOpenByHandleAt32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MountDirFD, std::uint32_t GuestHandle, std::int32_t Flags) {
  return OpenByHandleAt(Frame, MountDirFD, GuestHandle, Flags, GuestWordBits32);
}
