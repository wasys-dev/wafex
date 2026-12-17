// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestAltStack.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <signal.h>

namespace {
struct GuestStack64 {
  uint64_t ss_sp;
  int32_t ss_flags;
  uint32_t padding;
  uint64_t ss_size;
};
static_assert(sizeof(GuestStack64) == 24);
static_assert(offsetof(GuestStack64, ss_sp) == 0);
static_assert(offsetof(GuestStack64, ss_flags) == 8);
static_assert(offsetof(GuestStack64, ss_size) == 16);
static_assert(sizeof(GuestStack64) == sizeof(FEXCore::x86_64::stack_t));
static_assert(offsetof(GuestStack64, ss_sp) == offsetof(FEXCore::x86_64::stack_t, ss_sp));
static_assert(offsetof(GuestStack64, ss_flags) == offsetof(FEXCore::x86_64::stack_t, ss_flags));
static_assert(offsetof(GuestStack64, ss_size) == offsetof(FEXCore::x86_64::stack_t, ss_size));
static_assert(sizeof(stack_t) == sizeof(FEXCore::x86_64::stack_t));
static_assert(offsetof(stack_t, ss_sp) == offsetof(FEXCore::x86_64::stack_t, ss_sp));
static_assert(offsetof(stack_t, ss_flags) == offsetof(FEXCore::x86_64::stack_t, ss_flags));
static_assert(offsetof(stack_t, ss_size) == offsetof(FEXCore::x86_64::stack_t, ss_size));

struct GuestStack32 {
  uint32_t ss_sp;
  int32_t ss_flags;
  uint32_t ss_size;
};
static_assert(sizeof(GuestStack32) == 12);
static_assert(offsetof(GuestStack32, ss_sp) == 0);
static_assert(offsetof(GuestStack32, ss_flags) == 4);
static_assert(offsetof(GuestStack32, ss_size) == 8);
static_assert(sizeof(GuestStack32) == sizeof(FEXCore::x86::stack_t));
static_assert(offsetof(GuestStack32, ss_sp) == offsetof(FEXCore::x86::stack_t, ss_sp));
static_assert(offsetof(GuestStack32, ss_flags) == offsetof(FEXCore::x86::stack_t, ss_flags));
static_assert(offsetof(GuestStack32, ss_size) == offsetof(FEXCore::x86::stack_t, ss_size));

bool ValidateGuestBuffer(uint64_t Address, size_t Size) noexcept {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return Address != 0 && Address <= MaxAddress && Size <= MaxAddress - Address;
}

template<typename WireStack>
bool ReadGuestStack(WireStack& Stack, uint64_t Address) noexcept {
  if (!ValidateGuestBuffer(Address, sizeof(Stack))) {
    return false;
  }
  return Wasm64CopyFromUser(&Stack, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), sizeof(Stack)) == 0;
}

template<typename WireStack>
bool WriteGuestStack(uint64_t Address, const WireStack& Stack) noexcept {
  if (!ValidateGuestBuffer(Address, sizeof(Stack))) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Address)), &Stack, sizeof(Stack)) == 0;
}

stack_t ToHostStack(uint64_t SS, int32_t Flags, uint64_t Size) noexcept {
  stack_t Result {};
  Result.ss_sp = reinterpret_cast<void*>(static_cast<uintptr_t>(SS));
  Result.ss_flags = Flags;
  Result.ss_size = static_cast<size_t>(Size);
  return Result;
}

GuestStack64 ToGuestStack64(const stack_t& Stack) noexcept {
  return {
    .ss_sp = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Stack.ss_sp)),
    .ss_flags = Stack.ss_flags,
    .padding = 0,
    .ss_size = Stack.ss_size,
  };
}

bool ToGuestStack32(const stack_t& Stack, GuestStack32& Out) noexcept {
  const uintptr_t GuestSP = reinterpret_cast<uintptr_t>(Stack.ss_sp);
  if (GuestSP > UINT32_MAX || Stack.ss_size > UINT32_MAX) {
    return false;
  }
  Out = {
    .ss_sp = static_cast<uint32_t>(GuestSP),
    .ss_flags = Stack.ss_flags,
    .ss_size = static_cast<uint32_t>(Stack.ss_size),
  };
  return true;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigaltstack(FEXCore::Core::CpuStateFrame* Frame, uint64_t NewSS, uint64_t OldSS,
                                                                   uint32_t GuestWordBits) noexcept {
  if (Frame == nullptr || (GuestWordBits != 32 && GuestWordBits != 64)) {
    return static_cast<uint64_t>(-EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  stack_t NewHostStack {};
  stack_t OldHostStack {};
  const stack_t* NewHostStackPointer {};
  stack_t* OldHostStackPointer {};

  if (NewSS != 0) {
    if (GuestWordBits == 64) {
      GuestStack64 GuestStack {};
      if (!ReadGuestStack(GuestStack, NewSS)) {
        return static_cast<uint64_t>(-EFAULT);
      }
      NewHostStack = ToHostStack(GuestStack.ss_sp, GuestStack.ss_flags, GuestStack.ss_size);
    } else {
      GuestStack32 GuestStack {};
      if (!ReadGuestStack(GuestStack, NewSS)) {
        return static_cast<uint64_t>(-EFAULT);
      }
      NewHostStack = ToHostStack(GuestStack.ss_sp, GuestStack.ss_flags, GuestStack.ss_size);
    }
    NewHostStackPointer = &NewHostStack;
  }

  if (OldSS != 0) {
    OldHostStackPointer = &OldHostStack;
  }

  auto* Thread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (Thread == nullptr || FEX::HLE::_SyscallHandler == nullptr || FEX::HLE::_SyscallHandler->GetSignalDelegator() == nullptr) {
    return static_cast<uint64_t>(-EFAULT);
  }

  const uint64_t Result =
    FEX::HLE::_SyscallHandler->GetSignalDelegator()->RegisterGuestSigAltStack(Thread, NewHostStackPointer, OldHostStackPointer);
  if (Result != 0 || OldSS == 0) {
    return Result;
  }

  if (GuestWordBits == 64) {
    const GuestStack64 GuestStack = ToGuestStack64(OldHostStack);
    return WriteGuestStack(OldSS, GuestStack) ? 0 : static_cast<uint64_t>(-EFAULT);
  }

  GuestStack32 GuestStack {};
  if (!ToGuestStack32(OldHostStack, GuestStack)) {
    return static_cast<uint64_t>(-EFAULT);
  }
  return WriteGuestStack(OldSS, GuestStack) ? 0 : static_cast<uint64_t>(-EFAULT);
}
