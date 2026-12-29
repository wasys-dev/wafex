// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitChargeCurrentBlockBudget(LoweringContext& Context) {
  if (!Context.ExactInsnBudgetMode || Context.CurrentBlockGuestInsns == 0) {
    return;
  }
  auto& Function = Context.Function;
  if (Context.HasLocalBudget) {
    Function.LocalGet(WasmBudgetLocal);
    Function.I64Const(static_cast<int64_t>(Context.CurrentBlockGuestInsns));
    Function.I64Sub();
    Function.LocalSet(WasmBudgetLocal);
  } else {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at BB exit");
    Function.I32Const(static_cast<int32_t>(Context.CurrentBlockGuestInsns));
    Function.I32Sub();
    Require(Function.I32Store(BudgetOffset), "Wasm64 could not charge exact BB guest instructions");
  }
}

void EmitDispatchBudgetCheck(LoweringContext& Context, uint64_t GuestRIP) {
  auto& Function = Context.Function;
  constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
  constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);

  if (Context.ExactInsnBudgetMode) {
    // A 0-insn internal continuation BB (e.g. REP CMPS/SCAS/LODS loop header)
    // is already paid for by its owning instruction's BB. Checking budget < 1
    // after EntryBB charged 1 -> 0 causes an infinite yield loop at REP RIP.
    if (Context.CurrentBlockGuestInsns == 0) {
      // Non-budget cooperative IRQ / writer-state poll for 0-insn internal REP
      // continuation BBs: NEVER checks budget (so L1 budget=1 REP never stalls),
      // yet yields cleanly if Pointers.ExitFunctionLinker (WriterStatePtr) is set
      // and non-zero mid-REP (preventing huge-RCX REP from starving Linux IRQs).
      constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(WriterStatePtrOffset), "Wasm64 REP could not load WriterStatePtr");
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.IfUnlikely();
        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(0), "Wasm64 REP could not load WriterState");
        Function.IfUnlikely();
          Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
          Function.LocalSet(WasmActiveGuestRIPLocal);
          if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
            if (Context.HasDeferredSyscallR11) {
              EmitFlushDeferredSyscallR11(Function, Context.FastMem);
            }
            if (Context.HasLocalBudget) {
              EmitFlushLocalBudget(Function);
            }
            EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
            Function.LocalGet(WasmStateParameter);
            Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
            Require(Function.I64Store(RIPOffset, 3), "Wasm64 REP could not store yield guest RIP");
            Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
            Function.Return();
          }
        Function.End();
      Function.End();
      return;
    }
    // Check-only before executing this BB; EmitChargeCurrentBlockBudget charges
    // exact executed guest instructions at BB exit (never before a fault).
    const uint32_t Required = Context.CurrentBlockGuestInsns;
    if (Context.HasLocalBudget) {
      Function.LocalGet(WasmBudgetLocal);
      Function.I64Const(static_cast<int64_t>(Required));
      Function.I64LtU();
    } else {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget");
      Function.I64Const(static_cast<int64_t>(Required));
      Function.I64LtU();
    }
    Function.IfUnlikely();
    Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
    Function.LocalSet(WasmActiveGuestRIPLocal);
    if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
      if (Context.HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, Context.FastMem);
      }
      if (Context.HasLocalBudget) {
        EmitFlushLocalBudget(Function);
      }
      EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
      Function.LocalGet(WasmStateParameter);
      Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
      Require(Function.I64Store(RIPOffset, 3), "Wasm64 could not store the dispatch-budget guest RIP");
      Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
      Function.Return();
    }
    Function.End();
    return;
  }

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
    Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
    Function.LocalSet(WasmActiveGuestRIPLocal);
    if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
      if (Context.HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, Context.FastMem);
      }
      EmitFlushLocalBudget(Function);
      EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
      Function.LocalGet(WasmStateParameter);
      Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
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

  Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
  Function.LocalSet(WasmActiveGuestRIPLocal);
  // This exit is at a guest block boundary, where the local register cache can
  // be fully materialized before returning to the dispatcher.
  if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
    if (Context.HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, Context.FastMem);
    }
    EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
    Function.LocalGet(WasmStateParameter);
    Function.I64ConstPcRel(GuestRIP, Context.GuestEntry);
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
