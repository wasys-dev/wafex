// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestQuota.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/quota.h>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

#if !defined(SYS_quotactl_fd) && defined(__NR_quotactl_fd)
#define SYS_quotactl_fd __NR_quotactl_fd
#endif

#if !defined(SYS_quotactl_fd)
#error "The target Linux UAPI must define quotactl_fd"
#endif

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);

// These are the fixed x86-64 Linux generic-VFS ABI structures. XFS's Q_X*
// commands use separate layouts and are deliberately not decoded here.
static_assert(sizeof(struct if_dqinfo) == 24);
static_assert(offsetof(struct if_dqinfo, dqi_bgrace) == 0);
static_assert(offsetof(struct if_dqinfo, dqi_igrace) == 8);
static_assert(offsetof(struct if_dqinfo, dqi_flags) == 16);
static_assert(offsetof(struct if_dqinfo, dqi_valid) == 20);

static_assert(sizeof(struct if_dqblk) == 72);
static_assert(offsetof(struct if_dqblk, dqb_bhardlimit) == 0);
static_assert(offsetof(struct if_dqblk, dqb_bsoftlimit) == 8);
static_assert(offsetof(struct if_dqblk, dqb_curspace) == 16);
static_assert(offsetof(struct if_dqblk, dqb_ihardlimit) == 24);
static_assert(offsetof(struct if_dqblk, dqb_isoftlimit) == 32);
static_assert(offsetof(struct if_dqblk, dqb_curinodes) == 40);
static_assert(offsetof(struct if_dqblk, dqb_btime) == 48);
static_assert(offsetof(struct if_dqblk, dqb_itime) == 56);
static_assert(offsetof(struct if_dqblk, dqb_valid) == 64);

// i386 compat_if_dqblk has 4-byte alignment and no trailing 4-byte padding.
// The native x86-64 kernel syscall uses the 72-byte struct above.
constexpr std::size_t CompatIfDqblkSize = 68;
static_assert(CompatIfDqblkSize == offsetof(struct if_dqblk, dqb_valid) + sizeof(__u32));

// dqi_valid and the trailing dqb_id keep these two compat structures naturally
// byte-for-byte sized on i386 despite the narrower alignment of compat_u64.
constexpr std::size_t CompatIfDqinfoSize = 24;
constexpr std::size_t CompatIfNextDqblkSize = 72;
static_assert(CompatIfDqinfoSize == sizeof(struct if_dqinfo));
static_assert(sizeof(struct if_nextdqblk) == 72);
static_assert(CompatIfNextDqblkSize == sizeof(struct if_nextdqblk));
static_assert(offsetof(struct if_nextdqblk, dqb_valid) == 64);
static_assert(offsetof(struct if_nextdqblk, dqb_id) == 68);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t SyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max()) {
    return false;
  }
  return Size - 1 <= std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Address);
}

std::uint64_t HostPointer(const void* Pointer) noexcept {
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Pointer));
}

std::uint64_t RunQuotactlFD(std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, const void* Argument) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_quotactl_fd, FD, Command, ID, static_cast<long>(HostPointer(Argument)));
  return Result == -1 ? SyscallError() : static_cast<std::uint64_t>(Result);
}

template<std::size_t GuestSize, std::size_t HostSize = GuestSize>
std::uint64_t InputCommand(std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint64_t GuestArgument) noexcept {
  static_assert(GuestSize <= HostSize);
  alignas(8) std::array<std::byte, HostSize> Buffer {};
  const bool CopyFailed =
    !GuestRangeFits(GuestArgument, GuestSize) || Wasm64CopyFromUser(Buffer.data(), GuestPointer(GuestArgument), GuestSize) != 0;
  const void* HostArgument = CopyFailed ? reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max()) : Buffer.data();

  // Preserve quotactl_fd's fd/type/mount/permission checks. For a bad guest
  // range, let the kernel encounter a bad pointer only at the command's input
  // copy step, rather than reporting EFAULT before earlier kernel errors.
  return RunQuotactlFD(FD, Command, ID, HostArgument);
}

template<std::size_t GuestSize, std::size_t HostSize = GuestSize>
std::uint64_t OutputCommand(std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint64_t GuestArgument) noexcept {
  static_assert(GuestSize <= HostSize);
  alignas(8) std::array<std::byte, HostSize> Buffer {};
  const std::uint64_t Result = RunQuotactlFD(FD, Command, ID, Buffer.data());
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }

  if (!GuestRangeFits(GuestArgument, GuestSize) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), Buffer.data(), GuestSize) != 0) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t GuestQuotactlFD(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID,
                              std::uint64_t GuestArgument, bool Compat32) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command >> SUBCMDSHIFT) {
  case Q_GETFMT: return OutputCommand<sizeof(__u32)>(FD, Command, ID, GuestArgument);
  case Q_GETINFO:
    if (Compat32) {
      return OutputCommand<CompatIfDqinfoSize, sizeof(struct if_dqinfo)>(FD, Command, ID, GuestArgument);
    }
    return OutputCommand<sizeof(struct if_dqinfo)>(FD, Command, ID, GuestArgument);
  case Q_SETINFO:
    if (Compat32) {
      return InputCommand<CompatIfDqinfoSize, sizeof(struct if_dqinfo)>(FD, Command, ID, GuestArgument);
    }
    return InputCommand<sizeof(struct if_dqinfo)>(FD, Command, ID, GuestArgument);
  case Q_GETQUOTA:
    if (Compat32) {
      return OutputCommand<CompatIfDqblkSize, sizeof(struct if_dqblk)>(FD, Command, ID, GuestArgument);
    }
    return OutputCommand<sizeof(struct if_dqblk)>(FD, Command, ID, GuestArgument);
  case Q_SETQUOTA:
    if (Compat32) {
      return InputCommand<CompatIfDqblkSize, sizeof(struct if_dqblk)>(FD, Command, ID, GuestArgument);
    }
    return InputCommand<sizeof(struct if_dqblk)>(FD, Command, ID, GuestArgument);
  case Q_GETNEXTQUOTA:
    if (Compat32) {
      return OutputCommand<CompatIfNextDqblkSize, sizeof(struct if_nextdqblk)>(FD, Command, ID, GuestArgument);
    }
    return OutputCommand<sizeof(struct if_nextdqblk)>(FD, Command, ID, GuestArgument);
  case Q_QUOTAON:
  case Q_QUOTAOFF:
  case Q_SYNC:
    // quotactl_fd has no pathname argument. Its quota_enable/quota_disable
    // callbacks do not consume addr; legacy quota_on sees the kernel's
    // ERR_PTR(-EINVAL) path and returns that error before reading addr.
    return RunQuotactlFD(FD, Command, ID, nullptr);
  default:
    // Do not forward a guest pointer for commands outside generic VFS quota.
    // This also leaves XFS-specific Q_X* layouts to the kernel, which will
    // report its normal post-validation result when no buffer is supplied.
    return RunQuotactlFD(FD, Command, ID, nullptr);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestQuotactlFD64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint64_t GuestArgument) {
  return GuestQuotactlFD(Frame, FD, Command, ID, GuestArgument, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestQuotactlFD32(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint32_t GuestArgument) {
  return GuestQuotactlFD(Frame, FD, Command, ID, GuestArgument, true);
}
