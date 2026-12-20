// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestFcntl.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"
#include "Tools/LinuxEmulation/GuestOpenFlags.h"
#include "LinuxSyscalls/x32/Types.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <bit>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/types.h>

namespace {
// Linux UAPI include/uapi/linux/fcntl.h, based on F_LINUX_SPECIFIC_BASE=1024.
// The installed host libc headers may predate these commands.
constexpr int F_DUPFD_QUERY_COMMAND = 1027;
constexpr int F_CREATED_QUERY_COMMAND = 1028;

// Linux x86-64's UAPI flock has explicit padding around the 64-bit offsets.
// Decode the guest bytes explicitly rather than aliasing a potentially
// unaligned guest pointer as the host libc structure.
struct X64GuestFlock {
  std::int16_t Type;
  std::int16_t Whence;
  std::uint32_t Padding0;
  std::int64_t Start;
  std::int64_t Length;
  std::int32_t PID;
  std::uint32_t Padding1;
};
static_assert(sizeof(X64GuestFlock) == 32);
static_assert(offsetof(X64GuestFlock, Type) == 0);
static_assert(offsetof(X64GuestFlock, Whence) == 2);
static_assert(offsetof(X64GuestFlock, Start) == 8);
static_assert(offsetof(X64GuestFlock, Length) == 16);
static_assert(offsetof(X64GuestFlock, PID) == 24);

struct X64GuestOwner {
  std::int32_t Type;
  std::int32_t PID;
};
static_assert(sizeof(X64GuestOwner) == 8);

static_assert(sizeof(struct flock) == 32);
static_assert(offsetof(struct flock, l_type) == 0);
static_assert(offsetof(struct flock, l_whence) == 2);
static_assert(offsetof(struct flock, l_start) == 8);
static_assert(offsetof(struct flock, l_len) == 16);
static_assert(offsetof(struct flock, l_pid) == 24);
static_assert(sizeof(struct f_owner_ex) == 8);
static_assert(offsetof(struct f_owner_ex, type) == 0);
static_assert(offsetof(struct f_owner_ex, pid) == 4);
static_assert(sizeof(std::uint64_t) == 8);
static_assert(sizeof(long) == sizeof(std::uint64_t));

constexpr int F_GETLK64_COMMAND = 12;
constexpr int F_SETLK64_COMMAND = 13;
constexpr int F_SETLKW64_COMMAND = 14;

static_assert(sizeof(FEX::HLE::x32::flock_32) == 16);
static_assert(offsetof(FEX::HLE::x32::flock_32, l_start) == 4);
static_assert(offsetof(FEX::HLE::x32::flock_32, l_len) == 8);
static_assert(offsetof(FEX::HLE::x32::flock_32, l_pid) == 12);
static_assert(sizeof(FEX::HLE::x32::flock64_32) == 24);
static_assert(offsetof(FEX::HLE::x32::flock64_32, l_start) == 4);
static_assert(offsetof(FEX::HLE::x32::flock64_32, l_len) == 12);
static_assert(offsetof(FEX::HLE::x32::flock64_32, l_pid) == 20);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool Is32BitABI(WafexGuestFcntlABI ABI) noexcept {
  return ABI != WafexGuestFcntlABI::X86_64;
}

bool IsValidGuestAddressABI(std::uint64_t Address, std::size_t Size, WafexGuestFcntlABI ABI) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Address == 0) {
    return false;
  }
  if (Is32BitABI(ABI) && (Address > UINT32_MAX || Size > (std::uint64_t {1} << 32) - Address)) {
    return false;
  }
  return Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

bool ValidateGuestRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::size_t Size, std::uint32_t Protection,
                        WafexGuestFcntlABI ABI) noexcept {
  if (Size == 0) {
    return true;
  }
  return IsValidGuestAddressABI(Address, Size, ABI) && WafexValidateGuestRange(Frame, Address, Size, Protection) == 0;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, void* HostDestination, std::size_t Size,
                   WafexGuestFcntlABI ABI) noexcept {
  return IsValidGuestAddressABI(Address, Size, ABI) &&
         Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t Address, const void* HostSource, std::size_t Size,
                 WafexGuestFcntlABI ABI) noexcept {
  return IsValidGuestAddressABI(Address, Size, ABI) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

void ToHostFlock(const X64GuestFlock& Guest, struct flock& Host) noexcept {
  Host = {};
  Host.l_type = Guest.Type;
  Host.l_whence = Guest.Whence;
  Host.l_start = static_cast<decltype(Host.l_start)>(Guest.Start);
  Host.l_len = static_cast<decltype(Host.l_len)>(Guest.Length);
  Host.l_pid = static_cast<decltype(Host.l_pid)>(Guest.PID);
}

void FromHostFlock(const struct flock& Host, X64GuestFlock& Guest) noexcept {
  Guest = {};
  Guest.Type = Host.l_type;
  Guest.Whence = Host.l_whence;
  Guest.Start = static_cast<std::int64_t>(Host.l_start);
  Guest.Length = static_cast<std::int64_t>(Host.l_len);
  Guest.PID = static_cast<std::int32_t>(Host.l_pid);
}

bool IsFlockGetCommand(int Command) noexcept {
  return Command == F_GETLK || Command == F_OFD_GETLK;
}

bool IsFlockCommand(int Command) noexcept {
  return Command == F_GETLK || Command == F_SETLK || Command == F_SETLKW || Command == F_OFD_GETLK || Command == F_OFD_SETLK ||
         Command == F_OFD_SETLKW;
}

bool IsFlockCommandForABI(int Command, WafexGuestFcntlABI ABI) noexcept {
  if (IsFlockCommand(Command)) {
    return true;
  }
  if (Command == F_GETLK64_COMMAND || Command == F_SETLK64_COMMAND || Command == F_SETLKW64_COMMAND) {
    return ABI == WafexGuestFcntlABI::X86_32_Fcntl64;
  }
  return false;
}

bool IsOwnerGetCommand(int Command) noexcept {
  return Command == F_GETOWN_EX;
}

bool IsOwnerCommand(int Command) noexcept {
  return Command == F_GETOWN_EX || Command == F_SETOWN_EX;
}

bool IsRWHintGetCommand(int Command) noexcept {
  return Command == F_GET_RW_HINT || Command == F_GET_FILE_RW_HINT;
}

bool IsRWHintCommand(int Command) noexcept {
  return Command == F_GET_RW_HINT || Command == F_SET_RW_HINT || Command == F_GET_FILE_RW_HINT || Command == F_SET_FILE_RW_HINT;
}

std::uint64_t FcntlScalar(FEXCore::Core::CpuStateFrame* Frame, int FD, int Command, std::uint64_t Argument) {
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  long HostArgument = Command == F_DUPFD_QUERY_COMMAND ? std::bit_cast<long>(Argument) : static_cast<long>(Argument);
  if (Command == F_SETFL) {
    HostArgument = static_cast<long>(FEX::HLE::RemapFromX86Flags(FEX::HLE::GuestOpenFlagsAsX86(Frame, static_cast<int>(Argument))));
  }

  // F_CREATED_QUERY is defined without an argument. F_DUPFD_QUERY takes a
  // scalar descriptor number, carried as the full guest machine word; the
  // kernel applies its own int conversion after the usual fd validation.
  int Result;
  int HostError {};
  auto Invoke = [&] {
    errno = 0;
    Result = Command == F_CREATED_QUERY_COMMAND ? ::fcntl(FD, Command) : ::fcntl(FD, Command, HostArgument);
    if (Result == -1) {
      HostError = errno;
    }
  };

  // F_SETFL changes flags observed by managed positioned-I/O transactions.
  // Serialize only this nonblocking host call with the same VMA transaction
  // mutex those operations use; identity-memory execution keeps its old path.
  if (Command == F_SETFL && Frame->WasmAddressSpace != nullptr) {
    auto* Handler = FEX::HLE::_SyscallHandler;
    if (Handler == nullptr) {
      return ErrorResult(EIO);
    }
    auto VMALock = FEXCore::GuardSignalDeferringSectionWithFallback<std::unique_lock>(Handler->VMATracking.Mutex, Frame->Thread);
    Invoke();
  } else {
    Invoke();
  }

  if (Result == -1) {
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  if (Command == F_GETFL) {
    return static_cast<std::uint64_t>(FEX::HLE::GuestOpenFlagsAsX86(Frame, FEX::HLE::RemapToX86Flags(Result)));
  }
  return static_cast<std::uint64_t>(static_cast<std::int64_t>(Result));
}

int HostFlockCommand(int Command) noexcept {
  switch (Command) {
  case F_GETLK64_COMMAND: return F_GETLK;
  case F_SETLK64_COMMAND: return F_SETLK;
  case F_SETLKW64_COMMAND: return F_SETLKW;
  default: return Command;
  }
}

bool UsesWide32BitFlock(int Command, WafexGuestFcntlABI ABI) noexcept {
  if (ABI != WafexGuestFcntlABI::X86_32_Fcntl64) {
    return Command == F_OFD_GETLK || Command == F_OFD_SETLK || Command == F_OFD_SETLKW;
  }
  return Command == F_GETLK64_COMMAND || Command == F_SETLK64_COMMAND || Command == F_SETLKW64_COMMAND || Command == F_OFD_GETLK ||
         Command == F_OFD_SETLK || Command == F_OFD_SETLKW;
}

std::uint64_t FcntlFlock(FEXCore::Core::CpuStateFrame* Frame, int FD, int Command, std::uint64_t GuestAddress, WafexGuestFcntlABI ABI) {
  if (ABI == WafexGuestFcntlABI::X86_32 && (Command == F_GETLK64_COMMAND || Command == F_SETLK64_COMMAND || Command == F_SETLKW64_COMMAND ||
                                              Command == F_OFD_GETLK || Command == F_OFD_SETLK || Command == F_OFD_SETLKW)) {
    return ErrorResult(EINVAL);
  }

  const int HostCommand = HostFlockCommand(Command);
  const bool IsGet = IsFlockGetCommand(HostCommand);
  const bool Wide32BitFlock = Is32BitABI(ABI) && UsesWide32BitFlock(Command, ABI);
  std::size_t GuestLockSize {};
  struct flock HostLock {};
  if (ABI == WafexGuestFcntlABI::X86_64) {
    GuestLockSize = sizeof(X64GuestFlock);
    X64GuestFlock GuestLock {};
    if (!CopyFromGuest(Frame, GuestAddress, &GuestLock, GuestLockSize, ABI)) {
      return ErrorResult(EFAULT);
    }
    if (IsGet && !ValidateGuestRange(Frame, GuestAddress, GuestLockSize, FEXCore::CPU::WasmGuestAddressSpace::Write, ABI)) {
      return ErrorResult(EFAULT);
    }
    ToHostFlock(GuestLock, HostLock);
  } else if (Wide32BitFlock) {
    GuestLockSize = sizeof(FEX::HLE::x32::flock64_32);
    std::array<std::byte, sizeof(FEX::HLE::x32::flock64_32)> GuestLockBytes {};
    if (!CopyFromGuest(Frame, GuestAddress, GuestLockBytes.data(), GuestLockSize, ABI)) {
      return ErrorResult(EFAULT);
    }
    if (IsGet && !ValidateGuestRange(Frame, GuestAddress, GuestLockSize, FEXCore::CPU::WasmGuestAddressSpace::Write, ABI)) {
      return ErrorResult(EFAULT);
    }
    const auto GuestLock = std::bit_cast<FEX::HLE::x32::flock64_32>(GuestLockBytes);
    HostLock = static_cast<struct flock>(GuestLock);
  } else {
    GuestLockSize = sizeof(FEX::HLE::x32::flock_32);
    std::array<std::byte, sizeof(FEX::HLE::x32::flock_32)> GuestLockBytes {};
    if (!CopyFromGuest(Frame, GuestAddress, GuestLockBytes.data(), GuestLockSize, ABI)) {
      return ErrorResult(EFAULT);
    }
    if (IsGet && !ValidateGuestRange(Frame, GuestAddress, GuestLockSize, FEXCore::CPU::WasmGuestAddressSpace::Write, ABI)) {
      return ErrorResult(EFAULT);
    }
    const auto GuestLock = std::bit_cast<FEX::HLE::x32::flock_32>(GuestLockBytes);
    HostLock = static_cast<struct flock>(GuestLock);
  }

  errno = 0;
  const int Result = ::fcntl(FD, HostCommand, &HostLock);
  if (Result == -1) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  if (IsGet) {
    if (Is32BitABI(ABI) && !Wide32BitFlock) {
      constexpr auto CompatOffsetMax = std::numeric_limits<std::int32_t>::max();
      if (HostLock.l_start > CompatOffsetMax) {
        return ErrorResult(EOVERFLOW);
      }
      if (HostLock.l_len > CompatOffsetMax) {
        HostLock.l_len = CompatOffsetMax;
      }
    }

    if (ABI == WafexGuestFcntlABI::X86_64) {
      X64GuestFlock GuestLock {};
      FromHostFlock(HostLock, GuestLock);
      if (!CopyToGuest(Frame, GuestAddress, &GuestLock, GuestLockSize, ABI)) {
        return ErrorResult(EFAULT);
      }
    } else if (Wide32BitFlock) {
      const FEX::HLE::x32::flock64_32 GuestLock {HostLock};
      if (!CopyToGuest(Frame, GuestAddress, &GuestLock, GuestLockSize, ABI)) {
        return ErrorResult(EFAULT);
      }
    } else {
      const FEX::HLE::x32::flock_32 GuestLock {HostLock};
      if (!CopyToGuest(Frame, GuestAddress, &GuestLock, GuestLockSize, ABI)) {
        return ErrorResult(EFAULT);
      }
    }
    return static_cast<std::uint64_t>(Result);
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t FcntlOwner(FEXCore::Core::CpuStateFrame* Frame, int FD, int Command, std::uint64_t GuestAddress, WafexGuestFcntlABI ABI) {
  struct f_owner_ex HostOwner {};
  X64GuestOwner GuestOwner {};

  if (IsOwnerGetCommand(Command)) {
    if (!ValidateGuestRange(Frame, GuestAddress, sizeof(GuestOwner), FEXCore::CPU::WasmGuestAddressSpace::Write, ABI)) {
      return ErrorResult(EFAULT);
    }
  } else {
    if (!CopyFromGuest(Frame, GuestAddress, &GuestOwner, sizeof(GuestOwner), ABI)) {
      return ErrorResult(EFAULT);
    }
    HostOwner.type = static_cast<decltype(HostOwner.type)>(GuestOwner.Type);
    HostOwner.pid = static_cast<decltype(HostOwner.pid)>(GuestOwner.PID);
  }

  errno = 0;
  const int Result = ::fcntl(FD, Command, &HostOwner);
  if (Result == -1) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  if (IsOwnerGetCommand(Command)) {
    GuestOwner.Type = static_cast<std::int32_t>(HostOwner.type);
    GuestOwner.PID = static_cast<std::int32_t>(HostOwner.pid);
    if (!CopyToGuest(Frame, GuestAddress, &GuestOwner, sizeof(GuestOwner), ABI)) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t FcntlRWHint(FEXCore::Core::CpuStateFrame* Frame, int FD, int Command, std::uint64_t GuestAddress, WafexGuestFcntlABI ABI) {
  std::uint64_t Hint {};
  const bool IsGet = IsRWHintGetCommand(Command);
  if (IsGet) {
    if (!ValidateGuestRange(Frame, GuestAddress, sizeof(Hint), FEXCore::CPU::WasmGuestAddressSpace::Write, ABI)) {
      return ErrorResult(EFAULT);
    }
  } else if (!CopyFromGuest(Frame, GuestAddress, &Hint, sizeof(Hint), ABI)) {
    return ErrorResult(EFAULT);
  }

  errno = 0;
  const int Result = ::fcntl(FD, Command, &Hint);
  if (Result == -1) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (IsGet && !CopyToGuest(Frame, GuestAddress, &Hint, sizeof(Hint), ABI)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

bool IsPointerCommandForABI(int Command, WafexGuestFcntlABI ABI) noexcept {
  return IsFlockCommandForABI(Command, ABI) || IsOwnerCommand(Command) || IsRWHintCommand(Command);
}

std::uint64_t DispatchPointerCommand(FEXCore::Core::CpuStateFrame* Frame, int FD, int Command, std::uint64_t Argument, WafexGuestFcntlABI ABI) {
  if (IsFlockCommandForABI(Command, ABI)) {
    return FcntlFlock(Frame, FD, Command, Argument, ABI);
  }
  if (IsOwnerCommand(Command)) {
    return FcntlOwner(Frame, FD, Command, Argument, ABI);
  }
  if (IsRWHintCommand(Command)) {
    return FcntlRWHint(Frame, FD, Command, Argument, ABI);
  }
  return ErrorResult(EINVAL);
}

std::uint64_t FcntlEntry(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Command, std::uint64_t Argument,
                         WafexGuestFcntlABI ABI, bool AllowScalar) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (IsPointerCommandForABI(Command, ABI)) {
    return DispatchPointerCommand(Frame, FD, Command, Argument, ABI);
  }
  if (!AllowScalar) {
    return ErrorResult(EINVAL);
  }

  switch (Command) {
  case F_DUPFD:
  case F_DUPFD_CLOEXEC:
  case F_DUPFD_QUERY_COMMAND:
  case F_CREATED_QUERY_COMMAND:
  case F_GETFD:
  case F_SETFD:
  case F_GETFL:
  case F_SETFL:
  case F_GETOWN:
  case F_SETOWN:
  case F_GETSIG:
  case F_SETSIG:
  case F_SETLEASE:
  case F_GETLEASE:
  case F_NOTIFY:
  case F_SETPIPE_SZ:
  case F_GETPIPE_SZ:
  case F_ADD_SEALS:
  case F_GET_SEALS: return FcntlScalar(Frame, FD, Command, Argument);
  default: {
    // An unrecognized command may be a pointer-taking extension. Preserve
    // host EBADF/EINVAL behavior without exposing a guest address to libc.
    errno = 0;
    const int Result = ::fcntl(FD, Command, 0L);
    if (Result == -1) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<std::uint64_t>(static_cast<std::int64_t>(Result));
  }
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFcntl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Command, std::uint64_t Argument) {
  return FcntlEntry(Frame, FD, Command, Argument, WafexGuestFcntlABI::X86_64, true);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFcntlPointer(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Command, std::uint64_t Argument, WafexGuestFcntlABI ABI) {
  return FcntlEntry(Frame, FD, Command, Argument, ABI, false);
}
