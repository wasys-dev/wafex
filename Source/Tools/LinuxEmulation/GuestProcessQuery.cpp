// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestProcessQuery.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstdint>
#include <limits>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}
} // namespace

#if !defined(SYS_prctl)
#error "Wasm process-query support requires the target Linux prctl syscall number"
#endif

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestProcessQuery64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Option, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4, std::uint64_t Arg5) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const std::uint64_t GuestOutputAddress = Arg2;
  std::int32_t HostOutput {};
  const bool HasOutput = Option == PR_GET_PDEATHSIG || Option == PR_GET_CHILD_SUBREAPER;
  std::uint64_t HostTidAddressOutput {};
  const bool HasTidAddressOutput = Option == PR_GET_TID_ADDRESS;
  if (HasOutput) {
    Arg2 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostOutput));
  } else if (HasTidAddressOutput) {
    if (Frame->Thread == nullptr) {
      return ErrorResult(EFAULT);
    }
    Arg2 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostTidAddressOutput));
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_prctl, static_cast<long>(Option), static_cast<long>(Arg2), static_cast<long>(Arg3),
                                          static_cast<long>(Arg4), static_cast<long>(Arg5));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  if (HasOutput) {
    if (!ValidateGuestBuffer(GuestOutputAddress, sizeof(HostOutput))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError =
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutputAddress)), &HostOutput, sizeof(HostOutput));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  } else if (HasTidAddressOutput) {
    // Let the real prctl syscall enforce CONFIG_CHECKPOINT_RESTORE and its
    // EINVAL-before-copy behavior, but return FEX's guest clear_child_tid
    // address rather than the host thread's private pointer.
    auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
    if (ThreadObject == nullptr) {
      return ErrorResult(EFAULT);
    }
    const std::uint64_t GuestTidAddress = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ThreadObject->ThreadInfo.clear_child_tid));
    if (!ValidateGuestBuffer(GuestOutputAddress, sizeof(GuestTidAddress)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutputAddress)), &GuestTidAddress, sizeof(GuestTidAddress)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}
