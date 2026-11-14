// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSocketIoctl.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <asm/ioctls.h>
#include <cerrno>
#include <cstdint>
#include <linux/sockios.h>
#include <sys/ioctl.h>

namespace {
static_assert(sizeof(int) == 4);
static_assert(SIOCATMARK == 0x8905);
static_assert(SIOCOUTQ == 0x5411);
static_assert(TIOCOUTQ == 0x5411);
static_assert(SIOCOUTQ == TIOCOUTQ);
static_assert(SIOCOUTQNSD == 0x894B);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                          std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  // TIOCOUTQ is the x86-64 alias for SIOCOUTQ. The pinned kernel dispatches
  // both through sock_do_ioctl and writes one kernel int on success.
  case SIOCOUTQ:
  case SIOCATMARK:
  case SIOCOUTQNSD: {
    int Value {};
    errno = 0;
    const int Result = ::ioctl(FD, Command, &Value);
    if (Result == -1) {
      return ErrorResult(errno == 0 ? EIO : errno);
    }
    if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Value, sizeof(Value)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  default: return ErrorResult(ENOTTY);
  }
}
