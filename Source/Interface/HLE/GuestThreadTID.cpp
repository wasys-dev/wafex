// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestThreadTID.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestFutex.h"
#include "FEXWasm/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <linux/futex.h>

namespace FEX::HLE {
int CopyGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, std::int32_t TID) noexcept {
  if (Frame == nullptr) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &TID, sizeof(TID)) != 0) {
    return EFAULT;
  }
  return 0;
}

void ClearGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress) noexcept {
  if (CopyGuestTID(Frame, GuestAddress, 0) != 0) {
    return;
  }

  // Linux clear_child_tid uses a shared-key FUTEX_WAKE. The current Wasm
  // futex backend can reject shared-key wakeups; do not substitute PRIVATE,
  // which would falsely claim the Linux join notification semantics.
  (void)FEXWasmGuestFutex(Frame, GuestAddress, FUTEX_WAKE, 1, 0, 0, 0);
}
} // namespace FEX::HLE
