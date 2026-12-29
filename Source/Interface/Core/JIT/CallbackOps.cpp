// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitCallbackReturn(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)CodeNode;
  Require(IROp != nullptr, "Wasm64 callback-return lowering received null IR op");
  Require(IROp->Op == IR::IROps::OP_CALLBACKRETURN,
          "Wasm64 callback-return lowering received non-CallbackReturn opcode {}", IR::GetName(IROp->Op));

  // The runtime continuation owns callback refcounts and guest-SP restoration.
  // Materialize guest architectural state and return to that C++ boundary; no
  // host stack pivot or native-PC return belongs in this Wasm block.
  if (Context.PendingCarryInvert) {
    Context.Function.LocalGet(WasmNZCVLocal);
    Context.Function.I32Const(1 << 29);
    Context.Function.I32Xor();
    Context.Function.LocalSet(WasmNZCVLocal);
  }
  if (Context.HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Context.Function, Context.FastMem);
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Context.Function);
  }
  EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
  Context.Function.I64Const(static_cast<int64_t>(WasmExitReason::CallbackReturn));
  Context.Function.Return();
  Context.SawTerminator = true;
}
} // namespace FEXCore::CPU::Wasm64
