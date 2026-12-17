// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitDispatchBudgetCheck(LoweringContext& Context, uint64_t GuestRIP) {
  auto& Function = Context.Function;
  constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
  constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);

  if (Context.HasLocalBudget) {
    Function.LocalGet(WasmBudgetLocal);
    Function.I64Const(1);
    Function.I64Sub();
    Function.LocalTee(WasmBudgetLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.IfUnlikely();
    Function.I64Const(0);
    Function.LocalSet(WasmBudgetLocal);
    Function.I64Const(std::bit_cast<int64_t>(GuestRIP));
    Function.LocalSet(WasmActiveGuestRIPLocal);
    if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
      if (Context.HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, Context.FastMem);
      }
      EmitFlushLocalBudget(Function);
      EmitMaterializeGuestRegisters(Function, Context.DirtyRegisters);
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(std::bit_cast<int64_t>(GuestRIP));
      Require(Function.I64Store(RIPOffset, 3), "Wasm64 could not store the dispatch-budget guest RIP");
      Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
      Function.Return();
    }
    Function.End();
    return;
  }

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load the cooperative dispatch budget");
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Eqz();
  Function.IfUnlikely();

  Function.I64Const(std::bit_cast<int64_t>(GuestRIP));
  Function.LocalSet(WasmActiveGuestRIPLocal);
  // This exit is at a guest block boundary, where the local register cache can
  // be fully materialized before returning to the dispatcher.
  if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
    if (Context.HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, Context.FastMem);
    }
    EmitMaterializeGuestRegisters(Function, Context.DirtyRegisters);
    Function.LocalGet(WasmStateParameter);
    Function.I64Const(std::bit_cast<int64_t>(GuestRIP));
    Require(Function.I64Store(RIPOffset, 3), "Wasm64 could not store the dispatch-budget guest RIP");
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  }

  Function.End();
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(1);
  Function.I64Sub();
  Require(Function.I64Store32(BudgetOffset), "Wasm64 could not decrement the cooperative dispatch budget");
}
} // namespace FEXCore::CPU::Wasm64
