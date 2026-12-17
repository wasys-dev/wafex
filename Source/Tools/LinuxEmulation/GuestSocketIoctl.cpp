// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSocketIoctl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <asm/ioctls.h>
#include <cerrno>
#include <cstdint>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

namespace {
static_assert(sizeof(int) == 4);
static_assert(SIOCATMARK == 0x8905);
static_assert(SIOCGPGRP == 0x8904);
static_assert(FIOGETOWN == 0x8903);
static_assert(SIOCSPGRP == 0x8902);
static_assert(FIOSETOWN == 0x8901);
static_assert(SIOCOUTQ == 0x5411);
static_assert(TIOCOUTQ == 0x5411);
static_assert(SIOCOUTQ == TIOCOUTQ);
static_assert(SIOCOUTQNSD == 0x894B);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool GuestArgumentFitsHostInt(std::uint64_t GuestArgument) noexcept {
  return GuestArgument != 0 &&
         GuestArgument <= static_cast<std::uint64_t>(UINTPTR_MAX) - (sizeof(int) - 1);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSocketIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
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
  case SIOCOUTQNSD:
  case SIOCGPGRP:
  case FIOGETOWN: {
    if (FD < 0) {
      return ErrorResult(EBADF);
    }
    int Value {};
    errno = 0;
    const int Result = ::ioctl(FD, Command, &Value);
    if (Result == -1) {
      return ErrorResult(errno == 0 ? EIO : errno);
    }
    if (!GuestArgumentFitsHostInt(GuestArgument) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Value, sizeof(Value)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case SIOCSPGRP:
  case FIOSETOWN: {
    if (FD < 0) {
      return ErrorResult(EBADF);
    }
    int Value {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (GuestArgumentFitsHostInt(GuestArgument) &&
        Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Value)) == 0) {
      Argument = &Value;
    }
    errno = 0;
    const int Result = ::ioctl(FD, Command, Argument);
    if (Result == -1) {
      return ErrorResult(errno == 0 ? EIO : errno);
    }
    return static_cast<std::uint64_t>(Result);
  }
  default: return ErrorResult(ENOTTY);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestUnhandledIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                            std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (_IOC_DIR(Command) != _IOC_NONE || _IOC_SIZE(Command) != 0) {
    return ErrorResult(ENOTTY);
  }
  if ((Command >= 0x8900 && Command <= 0x89FF) ||
      (Command >= 0x5400 && Command <= 0x54FF && Command != FIOCLEX && Command != FIONCLEX)) {
    return ErrorResult(ENOTTY);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command),
                                           static_cast<long>(GuestArgument));
  if (Result == -1) {
    return ErrorResult(errno == 0 ? EIO : errno);
  }
  return static_cast<std::uint64_t>(Result);
}
