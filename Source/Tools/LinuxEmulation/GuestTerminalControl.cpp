// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestTerminalControl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <asm/ioctls.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(int) == 4, "x86-64 tty ioctl words are 32-bit ints");
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(TIOCGPGRP == 0x540F);
static_assert(TIOCSPGRP == 0x5410);
static_assert(TIOCGSID == 0x5429);
static_assert(TIOCGETD == 0x5424);
static_assert(TIOCSETD == 0x5423);
static_assert(TIOCSCTTY == 0x540E);
static_assert(TIOCNOTTY == 0x5422);
static_assert(TIOCEXCL == 0x540C);
static_assert(TIOCNXCL == 0x540D);
static_assert(TIOCPKT == 0x5420);
static_assert(TIOCGPKT == 0x80045438);
static_assert(TIOCGEXCL == 0x80045440);
static_assert(TCFLSH == 0x540B);
static_assert(TCXONC == 0x540A);
static_assert(TCSBRK == 0x5409);
static_assert(TCSBRKP == 0x5425);
static_assert(TIOCGSOFTCAR == 0x5419);
static_assert(TIOCSSOFTCAR == 0x541A);
static_assert(TIOCGDEV == 0x80045432);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t SyscallResult(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<std::uint64_t>(Result);
}

long HostIoctl(std::int32_t FD, std::uint32_t Command, unsigned long Argument) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), static_cast<long>(Argument));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

std::uint64_t GuestTerminalControl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                                   std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case TIOCGPGRP:
  case TIOCGSID:
  case TIOCGETD:
  case TIOCGSOFTCAR:
  case TIOCGDEV:
  case TIOCGPKT:
  case TIOCGEXCL: {
    // All these kernel outputs are four-byte words; copy the raw bits so
    // unsigned device numbers and signed tty values retain their ABI bytes.
    std::uint32_t Value {};
    const long Result = HostIoctl(FD, Command, static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&Value)));
    if (Result == -1) {
      return SyscallResult(Result);
    }
    if (!ValidateGuestBuffer(GuestArgument, sizeof(Value)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Value, sizeof(Value)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TIOCSPGRP:
  case TIOCSETD:
  case TIOCPKT:
  case TIOCSSOFTCAR: {
    std::uint32_t Value {};
    unsigned long HostArgument = static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&Value));
    if (!ValidateGuestBuffer(GuestArgument, sizeof(Value)) ||
        Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Value)) != 0) {
      // The kernel performs tty state checks before reading these words. Keep
      // that error precedence by letting its original get_user report EFAULT.
      HostArgument = static_cast<unsigned long>(UINTPTR_MAX);
    }
    return SyscallResult(HostIoctl(FD, Command, HostArgument));
  }
  case TIOCSCTTY:
  case TIOCNOTTY:
  case TIOCEXCL:
  case TIOCNXCL:
  case TCFLSH:
  case TCXONC:
  case TCSBRK:
  case TCSBRKP:
    // Forward the scalar word so Linux applies each command's validation and
    // narrowing rules without interpreting it as a guest pointer here.
    return SyscallResult(HostIoctl(FD, Command, static_cast<unsigned long>(GuestArgument)));
  default: return ErrorResult(ENOTTY);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestTerminalControl64(FEXCore::Core::CpuStateFrame* Frame,
                                                                                std::int32_t FD,
                                                                                std::uint32_t Command,
                                                                                std::uint64_t Argument) {
  return GuestTerminalControl(Frame, FD, Command, Argument);
}
