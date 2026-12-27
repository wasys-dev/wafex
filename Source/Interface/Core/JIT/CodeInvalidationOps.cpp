// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitThreadRemoveCodeEntry(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, uint32_t Import) {
  Require(IROp != nullptr, "Wasm64 code-invalidation lowering received null IR op");
  Require(IROp->Op == IR::IROps::OP_THREADREMOVECODEENTRY, "Wasm64 code-invalidation lowering received non-ThreadRemoveCodeEntry opcode {}",
          IR::GetName(IROp->Op));
  const auto* Op = Context.IR.GetOp<IR::IROp_ThreadRemoveCodeEntry>(CodeNode);
  Require(Op != nullptr, "Wasm64 code-invalidation lowering missing ThreadRemoveCodeEntry payload");

  if (Context.PendingCarryInvert) {
    // Normalize lazy CF before either SharedInvalidateExit or inline register
    // materialization so the restarted block observes the true guest carry flag.
    Context.Function.LocalGet(WasmNZCVLocal);
    Context.Function.I32Const(1 << 29);
    Context.Function.I32Xor();
    Context.Function.LocalSet(WasmNZCVLocal);
  }

  if (Context.SharedInvalidateExitDepth != 0) {
    EmitValue(Context.Function, Context.IR, Op->NewRIP, Context.GuestEntry);
    Context.Function.LocalSet(WasmActiveGuestRIPLocal);
    EmitValue(Context.Function, Context.IR, Op->EntryToInvalidate, Context.GuestEntry);
    const uint32_t Depth = Context.Function.CurrentControlDepth();
    Require(Depth >= Context.SharedInvalidateExitDepth, "Wasm64 shared invalidate exit block is not open");
    Require(Context.Function.Br(Depth - Context.SharedInvalidateExitDepth), "Wasm64 could not branch to shared invalidate exit");
    Context.SawTerminator = true;
    return;
  }

  // Flush deferred syscall R11 and local budget FIRST (matching SharedInvalidateExit
  // at IRCompiler.cpp:19854-19859) and BEFORE writing WasmScratchLocal0/1, because
  // EmitFlushDeferredSyscallR11 clobbers WasmScratchLocal0 when FastMem == nullptr.
  if (Context.HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Context.Function, Context.FastMem);
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Context.Function);
  }
  // The invalidation call materializes all guest state, so snapshot both inputs
  // before any frame writes. This also handles either input aliasing a fixed GPR.
  EmitValue(Context.Function, Context.IR, Op->EntryToInvalidate, Context.GuestEntry);
  Context.Function.LocalSet(WasmScratchLocal0);
  EmitValue(Context.Function, Context.IR, Op->NewRIP, Context.GuestEntry);
  Context.Function.LocalSet(WasmScratchLocal1);

  EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmScratchLocal1);
  Require(Context.Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip)), "Wasm64 could not store the restart RIP for code "
                                                                                        "invalidation");

  EmitBeginForeignCall(Context.Function);
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmScratchLocal0);
  Context.CallImport(Import);
  EmitFinishForeignCall(Context.Function, Context.UsedRegisters);
  Context.Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Context.Function.Return();
  Context.SawTerminator = true;
}
} // namespace FEXCore::CPU::Wasm64
