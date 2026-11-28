// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/SignalSyscall.h"

#include <cerrno>
#include <cstdint>

namespace FEX::HLE {

[[nodiscard]] constexpr bool ShouldDeferAsyncSignalDuringSyscall(bool Async, bool HasKernelFrame, bool MustDefer,
                                                                 bool GuestMasked, std::uint32_t SyscallDepth,
                                                                 bool SnapshotAvailable,
                                                                 const WasmSignals::SignalSyscallState& Snapshot) noexcept {
  if (!Async || !HasKernelFrame || MustDefer || GuestMasked || SyscallDepth == 0 || !SnapshotAvailable) {
    return false;
  }

  const bool Valid = (Snapshot.Flags & WasmSignals::ValidSyscall) != 0;
  const bool Restart = (Snapshot.Flags & WasmSignals::RestartSyscall) != 0;
  const bool ActuallyInterrupted = Valid && (Restart || Snapshot.Result == -EINTR);
  return !ActuallyInterrupted;
}

} // namespace FEX::HLE
