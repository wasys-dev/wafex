// SPDX-License-Identifier: MIT
/*
$info$
tags: LinuxSyscalls|Signal
$end_info$
*/

#include "LinuxSyscalls/SignalDelegator.h"

#include <FEXCore/Utils/LogManager.h>
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace FEX::HLE {
namespace {
  template<typename T>
  T CopyGuestSignalField(uint64_t GuestContextAddress, size_t Offset) {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(sizeof(size_t) <= sizeof(uint64_t));

    if (GuestContextAddress == 0 || GuestContextAddress > std::numeric_limits<uint64_t>::max() - Offset) {
      ERROR_AND_DIE_FMT("Guest signal context field address overflows");
    }
    const uint64_t FieldAddress = GuestContextAddress + Offset;
    if (FieldAddress > std::numeric_limits<uint64_t>::max() - sizeof(T)) {
      ERROR_AND_DIE_FMT("Guest signal context field range overflows");
    }

    std::array<std::byte, sizeof(T)> Bytes {};
    if (Wasm64CopyFromUser(Bytes.data(), reinterpret_cast<const void*>(FieldAddress), Bytes.size()) != 0) {
      ERROR_AND_DIE_FMT("Guest signal context altstack is outside readable Wasm linear memory");
    }
    return std::bit_cast<T>(Bytes);
  }

  ::stack_t ToHostStack(uint64_t GuestStackAddress, int GuestStackFlags, uint64_t GuestStackSize) {
    ::stack_t HostStack {};
    HostStack.ss_sp = reinterpret_cast<void*>(GuestStackAddress);
    HostStack.ss_flags = GuestStackFlags;
    HostStack.ss_size = static_cast<size_t>(GuestStackSize);
    return HostStack;
  }
} // namespace

void SignalDelegator::RestoreWasmGuestSignalStack(ThreadStateObject* Thread, uint64_t GuestContextAddress, bool IsRealtime32) {
  if (Thread == nullptr) {
    ERROR_AND_DIE_FMT("Cannot restore guest signal altstack without a live thread");
  }
  ::stack_t HostStack {};
  if (IsRealtime32) {
    constexpr size_t GuestStackOffset = offsetof(RTSigFrame_i32, uc) + offsetof(FEXCore::x86::ucontext_t, uc_stack);
    const auto GuestStack = CopyGuestSignalField<FEXCore::x86::stack_t>(GuestContextAddress, GuestStackOffset);
    HostStack = ToHostStack(static_cast<uint64_t>(GuestStack.ss_sp), GuestStack.ss_flags, GuestStack.ss_size);
  } else {
    constexpr size_t GuestStackOffset = offsetof(FEXCore::x86_64::ucontext_t, uc_stack);
    const auto GuestStack = CopyGuestSignalField<FEXCore::x86_64::stack_t>(GuestContextAddress, GuestStackOffset);
    const uint64_t GuestStackAddress = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestStack.ss_sp));
    HostStack = ToHostStack(GuestStackAddress, GuestStack.ss_flags, GuestStack.ss_size);
  }

  // rt_sigreturn ignores restore_altstack errors; the existing registration remains active
  // when RegisterGuestSigAltStack rejects the frame's saved stack description.
  (void)RegisterGuestSigAltStack(Thread, &HostStack, nullptr);
}
} // namespace FEX::HLE
