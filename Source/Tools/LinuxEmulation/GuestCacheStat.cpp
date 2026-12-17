// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestCacheStat.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Tools/LinuxEmulation/LinuxSyscalls/WasmSyscallNumbers.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_cachestat
#error "The Wafex runtime ABI must provide SYS_cachestat"
#endif

namespace {
struct X64CachestatRange {
  std::uint64_t Offset;
  std::uint64_t Length;
};

struct X64Cachestat {
  std::uint64_t CachedPages;
  std::uint64_t DirtyPages;
  std::uint64_t WritebackPages;
  std::uint64_t EvictedPages;
  std::uint64_t RecentlyEvictedPages;
};

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

int CopyCachestatRangeFromGuest(std::uint64_t Address, X64CachestatRange* Range) noexcept {
  return Wasm64CopyFromUser(Range, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), sizeof(*Range));
}

int CopyCachestatToGuest(std::uint64_t Address, const X64Cachestat* Statistics) noexcept {
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Statistics, sizeof(*Statistics));
}

bool GuestRecordRangeIsValid(std::uint64_t Address, std::size_t Size, std::uint32_t GuestWordBits) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Address == 0) {
    return false;
  }
  if (GuestWordBits == 32) {
    constexpr std::uint64_t GuestAddressLimit = std::uint64_t {1} << 32;
    return Address < GuestAddressLimit && Size <= GuestAddressLimit - Address;
  }
  return GuestWordBits == 64 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

std::uint64_t RunGuestCachestat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestRange,
                                std::uint64_t GuestCachestat, std::uint32_t Flags, std::uint32_t GuestWordBits) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const auto CheckDescriptorOnFault = [&](int FallbackError) noexcept -> std::uint64_t {
    errno = 0;
    if (::fcntl(FD, F_GETFD) == -1) {
      const int Error = errno;
      return ErrorResult(Error != 0 ? Error : EIO);
    }
    return ErrorResult(FallbackError);
  };

  X64CachestatRange Range {};
  if (!GuestRecordRangeIsValid(GuestRange, sizeof(Range), GuestWordBits)) {
    return CheckDescriptorOnFault(EFAULT);
  }
  const int RangeCopyError = CopyCachestatRangeFromGuest(GuestRange, &Range);
  if (RangeCopyError != 0) {
    return CheckDescriptorOnFault(RangeCopyError);
  }

  X64Cachestat Statistics {};
  // All pointer arguments passed to the host kernel refer to owned local
  // wire-format records. The host syscall performs hugetlb, permission and
  // flags checks in Linux order and returns real kernel cache statistics.
  // The count unit is the backing kernel's page size. A 64-KiB Wasm kernel
  // does not expose enough residency detail to reconstruct x86 4-KiB counts
  // for arbitrary partial-page ranges, so do not scale or synthesize counts.
  errno = 0;
  const long Result = Wafex::HostSyscall(static_cast<long>(SYS_cachestat), static_cast<unsigned long>(static_cast<std::uint32_t>(FD)),
                                          static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&Range)),
                                          static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&Statistics)),
                                          static_cast<unsigned long>(Flags));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  if (!GuestRecordRangeIsValid(GuestCachestat, sizeof(Statistics), GuestWordBits)) {
    return ErrorResult(EFAULT);
  }
  const int OutputCopyError = CopyCachestatToGuest(GuestCachestat, &Statistics);
  return OutputCopyError == 0 ? 0 : ErrorResult(OutputCopyError);
}
} // namespace

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Guest cachestat bridge requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::uint64_t) && sizeof(unsigned long) == sizeof(std::uint64_t), "Wasm64 syscall arguments must be "
                                                                                                       "machine-word sized");
static_assert(sizeof(X64CachestatRange) == 16 && offsetof(X64CachestatRange, Offset) == 0 && offsetof(X64CachestatRange, Length) == 8);
static_assert(sizeof(X64Cachestat) == 40 && offsetof(X64Cachestat, CachedPages) == 0 && offsetof(X64Cachestat, DirtyPages) == 8 &&
              offsetof(X64Cachestat, WritebackPages) == 16 && offsetof(X64Cachestat, EvictedPages) == 24 &&
              offsetof(X64Cachestat, RecentlyEvictedPages) == 32);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestCachestat64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestRange, std::uint64_t GuestCachestat, std::uint32_t Flags) {
  return RunGuestCachestat(Frame, FD, GuestRange, GuestCachestat, Flags, 64);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestCachestat32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestRange, std::uint32_t GuestCachestat, std::uint32_t Flags) {
  return RunGuestCachestat(Frame, FD, GuestRange, GuestCachestat, Flags, 32);
}
