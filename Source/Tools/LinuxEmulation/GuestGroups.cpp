// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestGroups.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <linux/limits.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 getgroups syscall ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 getgroups ABI uses 64-bit pointers");
static_assert(sizeof(gid_t) == sizeof(std::uint32_t), "Linux x86-64 guest gid_t must be 32 bits");
static_assert(NGROUPS_MAX == 65536, "getgroups buffer bound must match Linux NGROUPS_MAX");

namespace {
struct FreeGroups {
  void operator()(gid_t* Groups) const noexcept {
    std::free(Groups);
  }
};
using HostGroups = std::unique_ptr<gid_t, FreeGroups>;

struct FreeLegacyGroups {
  void operator()(std::uint16_t* Groups) const noexcept {
    std::free(Groups);
  }
};
using LegacyGroups = std::unique_ptr<std::uint16_t, FreeLegacyGroups>;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

long RawGetgroups(std::int32_t Count, gid_t* Groups) noexcept {
  const long HostAddress = static_cast<long>(reinterpret_cast<std::uintptr_t>(Groups));
  return ::syscall(static_cast<long>(SYS_getgroups), static_cast<long>(Count), HostAddress, 0L, 0L, 0L, 0L);
}

int ReadOverflowGID(std::uint16_t* OverflowGID) noexcept {
  constexpr char Path[] = "/proc/sys/kernel/overflowgid";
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
  *OverflowGID = static_cast<std::uint16_t>(Value);
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetgroups64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Count, std::uint64_t GuestGroups) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Count < 0) {
    return ErrorResult(EINVAL);
  }

  // Linux permits a null/invalid group pointer for the count query. Preserve
  // that behavior and avoid inspecting GuestGroups when Count is zero.
  if (Count == 0) {
    errno = 0;
    const long Result = RawGetgroups(0, nullptr);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<std::uint64_t>(Result);
  }

  // The kernel cannot return more than NGROUPS_MAX entries, even when the
  // caller supplies a larger count. Keep the original Count for syscall
  // semantics while bounding the owned host buffer independently.
  const std::size_t Capacity = std::min<std::size_t>(static_cast<std::size_t>(Count), NGROUPS_MAX);
  constexpr std::size_t kStackGroupCount = 32;
  gid_t StackGroups[kStackGroupCount];
  HostGroups HeapGroups {nullptr};
  gid_t* GroupsPtr = StackGroups;
  if (Capacity > kStackGroupCount) {
    HeapGroups.reset(static_cast<gid_t*>(std::malloc(Capacity * sizeof(gid_t))));
    if (!HeapGroups) {
      return ErrorResult(ENOMEM);
    }
    GroupsPtr = HeapGroups.get();
  }

  errno = 0;
  const long Result = RawGetgroups(Count, GroupsPtr);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<std::uint64_t>(Result) > Capacity) {
    return ErrorResult(EIO);
  }

  const std::size_t Bytes = static_cast<std::size_t>(Result) * sizeof(gid_t);
  if (Bytes != 0 &&
      (!ValidateGuestBuffer(GuestGroups, Bytes) ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestGroups)), GroupsPtr, Bytes) != 0)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetgroups16(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Count, std::uint32_t GuestGroups) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Count < 0) {
    return ErrorResult(EINVAL);
  }
  if (Count == 0) {
    errno = 0;
    const long Result = RawGetgroups(0, nullptr);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<std::uint64_t>(Result);
  }

  const std::size_t Capacity = std::min<std::size_t>(static_cast<std::size_t>(Count), NGROUPS_MAX);
  constexpr std::size_t kStackGroupCount = 32;
  gid_t StackGroups[kStackGroupCount];
  HostGroups HeapGroups {nullptr};
  gid_t* GroupsPtr = StackGroups;
  if (Capacity > kStackGroupCount) {
    HeapGroups.reset(static_cast<gid_t*>(std::malloc(Capacity * sizeof(gid_t))));
    if (!HeapGroups) {
      return ErrorResult(ENOMEM);
    }
    GroupsPtr = HeapGroups.get();
  }

  errno = 0;
  const long Result = RawGetgroups(Count, GroupsPtr);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<std::uint64_t>(Result) > Capacity) {
    return ErrorResult(EIO);
  }

  const std::size_t GroupCount = static_cast<std::size_t>(Result);
  bool NeedsOverflowGID {};
  for (std::size_t Index = 0; Index < GroupCount; ++Index) {
    NeedsOverflowGID |= GroupsPtr[Index] > UINT16_MAX;
  }
  std::uint16_t OverflowGID {};
  if (NeedsOverflowGID) {
    const int Error = ReadOverflowGID(&OverflowGID);
    if (Error != 0) {
      return ErrorResult(Error);
    }
  }

  for (std::size_t Index = 0; Index < GroupCount; ++Index) {
    const gid_t Group = GroupsPtr[Index];
    const std::uint16_t LegacyGroup = Group > UINT16_MAX ? OverflowGID : static_cast<std::uint16_t>(Group);
    const std::uint64_t Offset = static_cast<std::uint64_t>(Index) * sizeof(LegacyGroup);
    if (GuestGroups == 0 || Offset > std::numeric_limits<std::uint32_t>::max() - GuestGroups ||
        GuestGroups + Offset > std::numeric_limits<std::uint32_t>::max() - (sizeof(LegacyGroup) - 1)) {
      return ErrorResult(EFAULT);
    }
    const std::uint32_t EntryAddress = static_cast<std::uint32_t>(GuestGroups + Offset);
    if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(EntryAddress)), &LegacyGroup, sizeof(LegacyGroup)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return Result;
}
