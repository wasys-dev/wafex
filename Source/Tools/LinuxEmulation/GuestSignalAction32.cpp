// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSignalAction32.h"

#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/Types.h"
#include "LinuxSyscalls/x32/Types.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace {
using FEX::HLE::GuestSigAction;
using FEX::HLE::x32::GuestSigAction_32;
using FEX::HLE::x32::OldGuestSigAction_32;

static_assert(sizeof(GuestSigAction) == 32);
static_assert(sizeof(GuestSigAction_32) == 20);
static_assert(sizeof(OldGuestSigAction_32) == 16);
static_assert(offsetof(OldGuestSigAction_32, handler_32) == 0);
static_assert(offsetof(OldGuestSigAction_32, sa_mask) == 4);
static_assert(offsetof(OldGuestSigAction_32, sa_flags) == 8);
static_assert(offsetof(OldGuestSigAction_32, restorer_32) == 12);
static_assert(offsetof(GuestSigAction_32, handler_32) == 0);
static_assert(offsetof(GuestSigAction_32, sa_flags) == 4);
static_assert(offsetof(GuestSigAction_32, restorer_32) == 8);
static_assert(offsetof(GuestSigAction_32, sa_mask) == 12);
static_assert(std::is_trivially_copyable_v<GuestSigAction_32>);
static_assert(std::is_trivially_copyable_v<OldGuestSigAction_32>);
static_assert(std::endian::native == std::endian::little);

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool ValidateGuestBuffer(uint64_t GuestAddress, size_t Size) noexcept {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

template<typename CompatAction>
uint64_t RunSignalAction(FEXCore::Core::CpuStateFrame* Frame, int32_t Signal, uint64_t GuestActionAddress, uint64_t GuestOldActionAddress) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestSigAction Action {};
  const GuestSigAction* ActionPointer {};
  if (GuestActionAddress != 0) {
    std::array<std::byte, sizeof(CompatAction)> InputBytes {};
    if (!ValidateGuestBuffer(GuestActionAddress, InputBytes.size()) ||
        Wasm64CopyFromUser(InputBytes.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestActionAddress)), InputBytes.size()) != 0) {
      return ErrorResult(EFAULT);
    }
    const CompatAction CompatInput = std::bit_cast<CompatAction>(InputBytes);
    Action = static_cast<GuestSigAction>(CompatInput);
    constexpr uint64_t UnblockableSignals = (uint64_t {1} << (SIGKILL - 1)) | (uint64_t {1} << (SIGSTOP - 1));
    Action.sa_mask.Val &= ~UnblockableSignals;
    ActionPointer = &Action;
  }

  if (FEX::HLE::_SyscallHandler == nullptr || FEX::HLE::_SyscallHandler->GetSignalDelegator() == nullptr) {
    return ErrorResult(EFAULT);
  }

  GuestSigAction OldAction {};
  GuestSigAction* OldActionPointer = GuestOldActionAddress == 0 ? nullptr : &OldAction;
  const uint64_t Result = FEX::HLE::_SyscallHandler->GetSignalDelegator()->RegisterGuestSignalHandler(Signal, ActionPointer, OldActionPointer);
  if (Result != 0 || GuestOldActionAddress == 0) {
    return Result;
  }

  const CompatAction CompatOutput {OldAction};
  const auto OutputBytes = std::bit_cast<std::array<std::byte, sizeof(CompatAction)>>(CompatOutput);
  if (!ValidateGuestBuffer(GuestOldActionAddress, OutputBytes.size()) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestOldActionAddress)), OutputBytes.data(), OutputBytes.size()) != 0) {
    // The action installation is already committed, matching Linux syscall
    // ordering: failure to copy oldact out does not roll it back.
    return ErrorResult(EFAULT);
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigAction32(FEXCore::Core::CpuStateFrame* Frame, int32_t Signal,
                                                                   uint64_t GuestAction, uint64_t GuestOldAction) {
  return RunSignalAction<OldGuestSigAction_32>(Frame, Signal, GuestAction, GuestOldAction);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestRtSigAction32(FEXCore::Core::CpuStateFrame* Frame, int32_t Signal,
                                                                     uint64_t GuestAction, uint64_t GuestOldAction, uint64_t SigSetSize) {
  if (SigSetSize != sizeof(uint64_t)) {
    return ErrorResult(EINVAL);
  }
  return RunSignalAction<GuestSigAction_32>(Frame, Signal, GuestAction, GuestOldAction);
}
