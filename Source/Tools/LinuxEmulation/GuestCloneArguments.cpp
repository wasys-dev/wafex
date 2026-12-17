// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestCloneArguments.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFork.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/sched.h>
#include <limits>
#include <type_traits>

namespace {
constexpr std::uint64_t LinuxX86PageSize = 4096;
constexpr std::uint64_t CloneArgsSizeVer0 = 64;

static_assert(std::is_standard_layout_v<FEX::HLE::kernel_clone3_args>);
static_assert(sizeof(FEX::HLE::kernel_clone3_args) == 88);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, flags) == 0);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, pidfd) == 8);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, child_tid) == 16);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, parent_tid) == 24);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, exit_signal) == 32);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, stack) == 40);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, stack_size) == 48);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, tls) == 56);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, set_tid) == 64);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, set_tid_size) == 72);
static_assert(offsetof(FEX::HLE::kernel_clone3_args, cgroup) == 80);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool IsLinuxUserRange(std::uint64_t GuestAddress, std::uint64_t Size) noexcept {
  constexpr std::uint64_t TaskMaximum = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Size == 0 || (GuestAddress != 0 && GuestAddress <= TaskMaximum && Size <= TaskMaximum - GuestAddress);
}

int CopyGuestBytes(std::uint64_t GuestAddress, void* Destination, std::size_t Size) noexcept {
  if (!IsLinuxUserRange(GuestAddress, Size)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Destination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size);
}

int CheckUnknownTailZero(std::uint64_t GuestArgs, std::uint64_t Size) noexcept {
  constexpr std::uint64_t KnownSize = sizeof(FEX::HLE::kernel_clone3_args);
  if (GuestArgs > std::numeric_limits<std::uint64_t>::max() - (Size - 1)) {
    return EFAULT;
  }
  if (!IsLinuxUserRange(GuestArgs + KnownSize, Size - KnownSize)) {
    return EFAULT;
  }
  for (std::uint64_t Offset = KnownSize; Offset < Size; ++Offset) {
    std::uint8_t Value {};
    const int CopyError = CopyGuestBytes(GuestArgs + Offset, &Value, sizeof(Value));
    if (CopyError != 0) {
      return CopyError;
    }
    if (Value != 0) {
      return E2BIG;
    }
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClone3(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestArgs, std::uint64_t Size) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Match copy_clone_args_from_user: reject the size bounds before touching
  // the pointer, then check unknown trailing bytes before copying known fields.
  if (Size > LinuxX86PageSize) {
    return ErrorResult(E2BIG);
  }
  if (Size < CloneArgsSizeVer0) {
    return ErrorResult(EINVAL);
  }

  if (Size > sizeof(FEX::HLE::kernel_clone3_args)) {
    const int TailError = CheckUnknownTailZero(GuestArgs, Size);
    if (TailError != 0) {
      return ErrorResult(TailError);
    }
  }

  FEX::HLE::clone3_args Args {};
  Args.Type = FEX::HLE::TYPE_CLONE3;
  const std::size_t CopySize = static_cast<std::size_t>(std::min<std::uint64_t>(Size, sizeof(Args.args)));
  const int CopyError = CopyGuestBytes(GuestArgs, &Args.args, CopySize);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  const auto Flags = Args.args.flags;
  if ((Flags & CLONE_CLEAR_SIGHAND) || ((Flags & CLONE_PIDFD) && !(Flags & CLONE_THREAD))) {
    if (const auto Result = FEX::HLE::TryWasmGuestFork(Frame, Args)) {
      return *Result;
    }
  }
  return FEX::HLE::CloneHandler(Frame, &Args);
}
