// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSetgroups.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <linux/limits.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 setgroups syscall ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 setgroups ABI uses 64-bit pointers");
static_assert(sizeof(gid_t) == sizeof(std::uint32_t), "Linux x86-64 gid_t must be 32 bits");
static_assert(NGROUPS_MAX == 65536, "setgroups bound must match Linux NGROUPS_MAX");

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

constexpr std::uint32_t kStackGroupCount = 32;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

long RawSetgroups(std::uint32_t Count, const gid_t* Groups) noexcept {
  const long HostAddress = static_cast<long>(reinterpret_cast<std::uintptr_t>(Groups));
  return ::syscall(static_cast<long>(SYS_setgroups), static_cast<long>(Count), HostAddress, 0L, 0L, 0L, 0L);
}

int ProbeSetgroupsPermission() noexcept {
  // kernel/groups.c checks may_setgroups() before converting the signed count
  // to unsigned and rejecting values above NGROUPS_MAX. This sentinel request
  // therefore yields EPERM when disallowed and EINVAL when allowed, before
  // allocation, input access, or any credential change.
  errno = 0;
  const long Result = RawSetgroups(UINT32_MAX, nullptr);
  if (Result == -1) {
    const int HostError = errno;
    if (HostError == EPERM) {
      return EPERM;
    }
    if (HostError == EINVAL) {
      return 0;
    }
    return HostError == 0 ? EIO : HostError;
  }
  return EIO;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetgroups64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Count, std::uint64_t GuestGroups) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  int Error = ProbeSetgroupsPermission();
  if (Error != 0) {
    return ErrorResult(Error);
  }

  // The x86-64 syscall takes an int gidsetsize. Preserve its low-32-bit
  // conversion even when the guest's raw argument is wider.
  const std::uint32_t KernelCount = static_cast<std::uint32_t>(Count);
  if (KernelCount > NGROUPS_MAX) {
    return ErrorResult(EINVAL);
  }

  if (KernelCount == 0) {
    // Linux still requires permission for an empty setgroups request, checked
    // above, but does not read the pointer for a zero count.
    errno = 0;
    const long Result = RawSetgroups(0, nullptr);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<std::uint64_t>(Result);
  }

  gid_t StackGroups[kStackGroupCount];
  HostGroups HeapGroups {nullptr};
  gid_t* GroupsPtr = StackGroups;
  if (KernelCount > kStackGroupCount) {
    HeapGroups.reset(static_cast<gid_t*>(std::malloc(static_cast<std::size_t>(KernelCount) * sizeof(gid_t))));
    if (!HeapGroups) {
      return ErrorResult(ENOMEM);
    }
    GroupsPtr = HeapGroups.get();
  }

  const std::size_t Bytes = static_cast<std::size_t>(KernelCount) * sizeof(gid_t);
  if (!ValidateGuestBuffer(GuestGroups, Bytes) ||
      Wasm64CopyFromUser(GroupsPtr, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestGroups)), Bytes) != 0) {
    // Keep the kernel's permission-before-user-pointer precedence if setgroups
    // became unavailable between the initial probe and this copy.
    Error = ProbeSetgroupsPermission();
    return ErrorResult(Error == 0 ? EFAULT : Error);
  }

  errno = 0;
  const long Result = RawSetgroups(KernelCount, GroupsPtr);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetgroups16(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Count, std::uint32_t GuestGroups) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  int Error = ProbeSetgroupsPermission();
  if (Error != 0) {
    return ErrorResult(Error);
  }

  const std::uint32_t KernelCount = static_cast<std::uint32_t>(Count);
  if (KernelCount > NGROUPS_MAX) {
    return ErrorResult(EINVAL);
  }
  if (KernelCount == 0) {
    errno = 0;
    const long Result = RawSetgroups(0, nullptr);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<std::uint64_t>(Result);
  }

  std::uint16_t StackLegacy[kStackGroupCount];
  gid_t StackGroups[kStackGroupCount];
  LegacyGroups HeapLegacy {nullptr};
  HostGroups HeapGroups {nullptr};
  std::uint16_t* LegacyPtr = StackLegacy;
  gid_t* GroupsPtr = StackGroups;
  if (KernelCount > kStackGroupCount) {
    HeapLegacy.reset(static_cast<std::uint16_t*>(std::malloc(static_cast<std::size_t>(KernelCount) * sizeof(std::uint16_t))));
    if (!HeapLegacy) {
      return ErrorResult(ENOMEM);
    }
    HeapGroups.reset(static_cast<gid_t*>(std::malloc(static_cast<std::size_t>(KernelCount) * sizeof(gid_t))));
    if (!HeapGroups) {
      return ErrorResult(ENOMEM);
    }
    LegacyPtr = HeapLegacy.get();
    GroupsPtr = HeapGroups.get();
  }

  const std::size_t Bytes = static_cast<std::size_t>(KernelCount) * sizeof(std::uint16_t);
  if (GuestGroups == 0 || Bytes > std::numeric_limits<std::uint32_t>::max() - GuestGroups ||
      Wasm64CopyFromUser(LegacyPtr, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestGroups)), Bytes) != 0) {
    Error = ProbeSetgroupsPermission();
    return ErrorResult(Error == 0 ? EFAULT : Error);
  }

  for (std::uint32_t Index = 0; Index < KernelCount; ++Index) {
    const std::uint16_t Group = LegacyPtr[Index];
    // Linux low2highgid() reserves the old -1 value as the unmapped gid.
    GroupsPtr[Index] = Group == UINT16_MAX ? static_cast<gid_t>(UINT32_MAX) : static_cast<gid_t>(Group);
  }

  errno = 0;
  const long Result = RawSetgroups(KernelCount, GroupsPtr);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}
