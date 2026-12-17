// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestIdentity.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 identity syscall ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 identity ABI uses 64-bit pointers");
static_assert(sizeof(uid_t) == sizeof(std::uint32_t), "Linux x86-64 uid_t must be 32 bits");
static_assert(sizeof(gid_t) == sizeof(std::uint32_t), "Linux x86-64 gid_t must be 32 bits");

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

std::uint64_t GetresIdentity(FEXCore::Core::CpuStateFrame* Frame, long SyscallNumber, std::uint64_t RealID, std::uint64_t EffectiveID,
                             std::uint64_t SavedID) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Keep all kernel writes in host-owned storage. Copy them to guest memory in
  // syscall order so aliases and a later-pointer EFAULT preserve Linux's
  // observable partial-write behavior.
  std::uint32_t HostIDs[3] {};
  errno = 0;
  const long Result = ::syscall(SyscallNumber, static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[0])),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[1])),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[2])), 0L, 0L, 0L);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  const std::uint64_t GuestIDs[3] {RealID, EffectiveID, SavedID};
  for (std::size_t Index = 0; Index < 3; ++Index) {
    if (!ValidateGuestBuffer(GuestIDs[Index], sizeof(HostIDs[Index]))) {
      return ErrorResult(EFAULT);
    }
    void* GuestOutput = reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestIDs[Index]));
    if (Wasm64CopyToUser(GuestOutput, &HostIDs[Index], sizeof(HostIDs[Index])) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}

int ReadOverflowIDImpl(const char* Path, std::uint16_t* OverflowID) noexcept {
  errno = 0;
  const long FD = ::syscall(static_cast<long>(SYS_openat), static_cast<long>(AT_FDCWD),
                            static_cast<long>(reinterpret_cast<std::uintptr_t>(Path)), static_cast<long>(O_RDONLY | O_CLOEXEC), 0L, 0L, 0L);
  if (FD < 0) {
    return errno == 0 ? EIO : errno;
  }

  char Buffer[32] {};
  std::size_t Used {};
  int Error {};
  while (Used < sizeof(Buffer)) {
    errno = 0;
    const long Result = ::syscall(static_cast<long>(SYS_read), FD, static_cast<long>(reinterpret_cast<std::uintptr_t>(Buffer + Used)),
                                  static_cast<long>(sizeof(Buffer) - Used), 0L, 0L, 0L);
    if (Result < 0) {
      Error = errno == 0 ? EIO : errno;
      break;
    }
    if (Result == 0) {
      break;
    }
    Used += static_cast<std::size_t>(Result);
  }
  ::syscall(static_cast<long>(SYS_close), FD, 0L, 0L, 0L, 0L, 0L);
  if (Error != 0) {
    return Error;
  }
  if (Used == 0 || Used == sizeof(Buffer)) {
    return EIO;
  }

  std::size_t DigitsEnd {};
  while (DigitsEnd < Used && Buffer[DigitsEnd] >= '0' && Buffer[DigitsEnd] <= '9') {
    ++DigitsEnd;
  }
  if (DigitsEnd == 0 || (DigitsEnd != Used && !(DigitsEnd + 1 == Used && Buffer[DigitsEnd] == '\n'))) {
    return EIO;
  }

  std::uint32_t Value {};
  const auto ParseResult = std::from_chars(Buffer, Buffer + DigitsEnd, Value);
  if (ParseResult.ec != std::errc {} || ParseResult.ptr != Buffer + DigitsEnd || Value > UINT16_MAX) {
    return EIO;
  }
  *OverflowID = static_cast<std::uint16_t>(Value);
  return 0;
}

std::uint64_t GetresIdentity16(FEXCore::Core::CpuStateFrame* Frame, long SyscallNumber, const char* OverflowIDPath, std::uint32_t RealID,
                               std::uint32_t EffectiveID, std::uint32_t SavedID) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint32_t HostIDs[3] {};
  errno = 0;
  const long Result = ::syscall(SyscallNumber, static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[0])),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[1])),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostIDs[2])), 0L, 0L, 0L);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  const std::uint32_t GuestIDs[3] {RealID, EffectiveID, SavedID};
  std::uint16_t OverflowID {};
  bool OverflowLoaded {};
  for (std::size_t Index = 0; Index < 3; ++Index) {
    const std::uint32_t HostID = HostIDs[Index];
    std::uint16_t GuestID {};
    if ((HostID & ~std::uint32_t {UINT16_MAX}) != 0) {
      if (!OverflowLoaded) {
        const int Error = ReadOverflowIDImpl(OverflowIDPath, &OverflowID);
        if (Error != 0) {
          return ErrorResult(Error);
        }
        OverflowLoaded = true;
      }
      GuestID = OverflowID;
    } else {
      GuestID = static_cast<std::uint16_t>(HostID);
    }

    if (!ValidateGuestBuffer(GuestIDs[Index], sizeof(GuestID))) {
      return ErrorResult(EFAULT);
    }
    void* const GuestOutput = reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestIDs[Index]));
    if (Wasm64CopyToUser(GuestOutput, &GuestID, sizeof(GuestID)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

namespace FEX::HLE {
int ReadOverflowID(const char* ProcPath, std::uint16_t* OverflowID) noexcept {
  return ReadOverflowIDImpl(ProcPath, OverflowID);
}
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetresuid64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t RealUID, std::uint64_t EffectiveUID, std::uint64_t SavedUID) {
  return GetresIdentity(Frame, static_cast<long>(SYS_getresuid), RealUID, EffectiveUID, SavedUID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetresgid64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t RealGID, std::uint64_t EffectiveGID, std::uint64_t SavedGID) {
  return GetresIdentity(Frame, static_cast<long>(SYS_getresgid), RealGID, EffectiveGID, SavedGID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetresuid16(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t RealUID, std::uint32_t EffectiveUID, std::uint32_t SavedUID) {
  return GetresIdentity16(Frame, static_cast<long>(SYS_getresuid), "/proc/sys/kernel/overflowuid", RealUID, EffectiveUID, SavedUID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetresgid16(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t RealGID, std::uint32_t EffectiveGID, std::uint32_t SavedGID) {
  return GetresIdentity16(Frame, static_cast<long>(SYS_getresgid), "/proc/sys/kernel/overflowgid", RealGID, EffectiveGID, SavedGID);
}
