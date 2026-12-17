// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/BorrowedSignalAction.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <signal.h>

namespace FEX::HLE {

namespace {
constexpr int KillSignal = 9;
constexpr int StopSignal = 19;
constexpr std::uint64_t IgnoreHandler = 1;
constexpr std::uint64_t UnblockableMask = (1ULL << (KillSignal - 1)) | (1ULL << (StopSignal - 1));
constexpr std::uint64_t X86ExposeTagBits = 0x00000800;
constexpr std::uint64_t X86Restorer = 0x04000000;
constexpr std::uint64_t X86ActionFlags = SA_NOCLDSTOP | SA_NOCLDWAIT | SA_SIGINFO | SA_ONSTACK | SA_RESTART |
                                         SA_NODEFER | static_cast<std::uint32_t>(SA_RESETHAND) | X86ExposeTagBits | X86Restorer;

bool ValidSignal(int Signal) noexcept {
  return Signal >= 1 && Signal <= 64;
}
} // namespace

void BorrowedSignalActions::SetInheritedIgnore(int Signal) noexcept {
  if (ValidSignal(Signal) && Signal != KillSignal && Signal != StopSignal) {
    Actions[Signal - 1] = Action {.Handler = IgnoreHandler};
  }
}

bool BorrowedSignalActions::IsIgnored(int Signal) const noexcept {
  return ValidSignal(Signal) && Actions[Signal - 1].Handler == IgnoreHandler;
}

std::uint64_t BorrowedSignalActions::Syscall(FEXCore::Core::CpuStateFrame* Frame, int Signal, std::uint64_t GuestNew,
                                            std::uint64_t GuestOld, std::uint64_t SigsetSize) noexcept {
  static_assert(sizeof(Action) == 32);
  static_assert(offsetof(Action, Handler) == 0 && offsetof(Action, Flags) == 8 &&
                offsetof(Action, Restorer) == 16 && offsetof(Action, Mask) == 24);
  if (SigsetSize != sizeof(std::uint64_t) || (!GuestNew && !ValidSignal(Signal))) {
    return static_cast<std::uint64_t>(-EINVAL);
  }
  if (!Frame) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  Action Next;
  // Linux copies the proposed action before validating the signal number.
  if (GuestNew != 0 &&
      (GuestNew > std::numeric_limits<std::uintptr_t>::max() - sizeof(Next) ||
       Wasm64CopyFromUser(&Next, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestNew)), sizeof(Next)) != 0)) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  if (!ValidSignal(Signal) || (GuestNew && (Signal == KillSignal || Signal == StopSignal))) {
    return static_cast<std::uint64_t>(-EINVAL);
  }
  const Action Old = Actions[Signal - 1];
  if (GuestNew) {
    if (Next.Handler != 0 && Next.Handler != IgnoreHandler) {
      return static_cast<std::uint64_t>(-EOPNOTSUPP);
    }
    // Linux strips unknown flags, including the SA_UNSUPPORTED probe bit.
    Next.Flags &= X86ActionFlags;
    Next.Mask &= ~UnblockableMask;
    Actions[Signal - 1] = Next;
  }
  // As with rt_sigaction, a failing old-action copy leaves the update applied.
  if (GuestOld != 0 &&
      (GuestOld > std::numeric_limits<std::uintptr_t>::max() - sizeof(Old) ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOld)), &Old, sizeof(Old)) != 0)) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  return 0;
}

} // namespace FEX::HLE
