// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestProcessName.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::size_t LinuxTaskCommLen = 16;
constexpr std::size_t LinuxSetNameReadLen = LinuxTaskCommLen - 1;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

const void* CopyGuestName(std::uint64_t GuestAddress, std::array<char, LinuxTaskCommLen>& HostName) noexcept {
  for (std::size_t Index = 0; Index < LinuxSetNameReadLen; ++Index) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - Index) {
      return reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max());
    }

    const std::uint64_t CurrentAddress = GuestAddress + Index;
    if (CurrentAddress > std::numeric_limits<std::uintptr_t>::max()) {
      return reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max());
    }

    if (Wasm64CopyFromUser(&HostName[Index], reinterpret_cast<const void*>(static_cast<std::uintptr_t>(CurrentAddress)), 1) != 0) {
      return reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max());
    }
    if (HostName[Index] == '\0') {
      break;
    }
  }

  // Linux sets comm[TASK_COMM_LEN - 1] to NUL and reads at most 15 bytes.
  HostName[LinuxSetNameReadLen] = '\0';
  return HostName.data();
}
} // namespace

#if !defined(SYS_prctl)
#error "Wasm process-name support requires the target Linux prctl syscall number"
#endif

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestProcessName64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Option, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4, std::uint64_t Arg5) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const std::uint64_t GuestNameAddress = Arg2;
  std::array<char, LinuxTaskCommLen> HostName {};
  const void* HostNamePointer {};
  switch (Option) {
  case PR_SET_NAME:
    HostNamePointer = CopyGuestName(Arg2, HostName);
    Arg2 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostNamePointer));
    break;
  case PR_GET_NAME:
    HostNamePointer = HostName.data();
    Arg2 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostNamePointer));
    break;
  default:
    // The dispatcher routes only PR_SET_NAME/PR_GET_NAME here. Passing other
    // options through keeps the raw prctl argument behavior if called directly.
    break;
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_prctl, static_cast<long>(Option), static_cast<long>(Arg2), static_cast<long>(Arg3),
                                          static_cast<long>(Arg4), static_cast<long>(Arg5));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  if (Option == PR_GET_NAME) {
    constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
    if (GuestNameAddress == 0 || GuestNameAddress > MaxAddress || HostName.size() > MaxAddress - GuestNameAddress ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestNameAddress)), HostName.data(), HostName.size()) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}
