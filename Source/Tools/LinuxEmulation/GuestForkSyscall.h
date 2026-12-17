// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

// Issues the existing raw syscall_flags clone syscall entry and converts its
// Linux -errno result to the libc syscall convention expected by CloneFork.
extern "C" FEX_DEFAULT_VISIBILITY std::int32_t WafexCloneFork(std::uint64_t Flags);

namespace FEX::HLE {

struct WasmForkStack {
  void* Base {};
};

// Reserve a callback stack before acquiring the fork locks. Returns 0 or -1
// with errno set. The callback clone syscall enforces the single-user-mm gate.
int PrepareWasmForkStack(WasmForkStack& Stack) noexcept;
int CloneWasmFork(const WasmForkStack& Stack, int (*Entry)(void*), void* Arg, bool SuspendParent, int* PIDFD = nullptr) noexcept;
// Shared-memory callback clone; the parent remains suspended until child exit
// or exec. The caller owns separate child TLS and the callback stack lifetime.
int CloneWasmSharedVFork(const WasmForkStack& Stack, int (*Entry)(void*), void* Arg) noexcept;
void ReleaseWasmForkStack(WasmForkStack& Stack) noexcept;

} // namespace FEX::HLE
