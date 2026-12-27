// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/FastSyscallContext.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

// Emits the live Syscall User Dispatch (SUD) guard for x86-64 inline fast
// syscall paths: verifies FastCtx->SudEnabledPtr != nullptr and
// *FastCtx->SudEnabledPtr == 0, branching via BranchMissFn otherwise.
//
// Dispatcher.cpp populates ThreadFastSyscallContext when !SudActive at entry,
// and FlagSingleThreadedNoCustomSig does NOT cover dynamic SUD enablement.
// This matches Arm64 (BranchOps.cpp) and WafexFastSyscall (Dispatcher.cpp).
template <typename WasmBuilder, typename RequireFn, typename BranchMissFn>
void EmitFastSyscallSudGate(
    WasmBuilder& Function,
    uint32_t FastCtxLocal,
    uint32_t ScratchLocal,
    RequireFn&& RequireCheck,
    BranchMissFn&& BranchMiss) {
  Function.LocalGet(FastCtxLocal);
  RequireCheck(
      Function.I64Load(offsetof(WasmFastSyscallContext, SudEnabledPtr)),
      "Wasm64 could not load FastSyscallContext::SudEnabledPtr at inline syscall");
  Function.LocalTee(ScratchLocal);
  Function.I64Eqz();
  BranchMiss("Wasm64 could not branch on null SudEnabledPtr at inline syscall");
  Function.LocalGet(ScratchLocal);
  RequireCheck(
      Function.I32Load(0),
      "Wasm64 could not load SudEnabled at inline syscall");
  BranchMiss("Wasm64 could not branch on active SUD at inline syscall");
}

} // namespace FEXCore::CPU::Wasm64
