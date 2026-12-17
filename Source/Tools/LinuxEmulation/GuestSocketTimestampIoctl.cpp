// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSocketTimestampIoctl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/sockios.h>
#include <sys/ioctl.h>

namespace {
static_assert(sizeof(std::int64_t) == 8);
static_assert(SIOCGSTAMP_OLD == 0x8906);
static_assert(SIOCGSTAMPNS_OLD == 0x8907);
static_assert(SIOCGSTAMP_NEW == 0x80108906);
static_assert(SIOCGSTAMPNS_NEW == 0x80108907);

// x86-64 old timeval/timespec and the new time64 requests are all 16-byte
// wire objects. timeval stores microseconds in its second signed 64-bit word;
// timespec stores nanoseconds. Use explicit fields instead of host libc's
// timeval/timespec declarations.
struct X64SocketTimestamp {
  std::int64_t Seconds;
  std::int64_t Subsecond;
};
static_assert(sizeof(X64SocketTimestamp) == 16);
static_assert(offsetof(X64SocketTimestamp, Seconds) == 0);
static_assert(offsetof(X64SocketTimestamp, Subsecond) == 8);

// i386's old timeval/timeval32 and timespec32 both contain two signed
// 32-bit fields. The time64 requests use X64SocketTimestamp above.
struct X32SocketTimestampOld {
  std::int32_t Seconds;
  std::int32_t Subsecond;
};
static_assert(sizeof(X32SocketTimestampOld) == 8);
static_assert(offsetof(X32SocketTimestampOld, Seconds) == 0);
static_assert(offsetof(X32SocketTimestampOld, Subsecond) == 4);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

// Keep the kernel ioctl ahead of guest copyout in both ABIs. This preserves
// fd and timestamp-availability errors when the guest output address is bad.
int ReadHostTimestamp(std::int32_t FD, std::uint32_t Command, X64SocketTimestamp& Timestamp, int& Result) noexcept {
  if (FD < 0) {
    Result = -1;
    return EBADF;
  }
  errno = 0;
  Result = ::ioctl(FD, Command, &Timestamp);
  return Result == -1 ? (errno == 0 ? EIO : errno) : 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSocketTimestampIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case SIOCGSTAMP_OLD:
  case SIOCGSTAMPNS_OLD:
  case SIOCGSTAMP_NEW:
  case SIOCGSTAMPNS_NEW: {
    X64SocketTimestamp Timestamp {};
    int Result {};
    if (const int Error = ReadHostTimestamp(FD, Command, Timestamp, Result); Error != 0) {
      return ErrorResult(Error);
    }
    if (!GuestRangeFits(GuestArgument, sizeof(Timestamp)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Timestamp, sizeof(Timestamp)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  default: return ErrorResult(ENOTTY);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSocketTimestampIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint32_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case SIOCGSTAMP_OLD:
  case SIOCGSTAMPNS_OLD: {
    X64SocketTimestamp HostTimestamp {};
    int Result {};
    if (const int Error = ReadHostTimestamp(FD, Command, HostTimestamp, Result); Error != 0) {
      return ErrorResult(Error);
    }

    // The x86 compat kernel writes old timeval32/timespec32 fields by signed
    // 32-bit conversion and does not report EOVERFLOW for large seconds.
    const X32SocketTimestampOld GuestTimestamp {
      static_cast<std::int32_t>(HostTimestamp.Seconds),
      static_cast<std::int32_t>(HostTimestamp.Subsecond),
    };
    if (!GuestRangeFits(GuestArgument, sizeof(GuestTimestamp)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &GuestTimestamp, sizeof(GuestTimestamp)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case SIOCGSTAMP_NEW:
  case SIOCGSTAMPNS_NEW: {
    X64SocketTimestamp Timestamp {};
    int Result {};
    if (const int Error = ReadHostTimestamp(FD, Command, Timestamp, Result); Error != 0) {
      return ErrorResult(Error);
    }
    if (!GuestRangeFits(GuestArgument, sizeof(Timestamp)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Timestamp, sizeof(Timestamp)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  default: return ErrorResult(ENOTTY);
  }
}
