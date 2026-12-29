// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
void EmitSegmentDescriptor(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 segment-descriptor lowering received null IR op");
  Require(Context.SystemImports != nullptr, "Wasm64 segment-descriptor lowering has no system imports");
  Require(Context.SystemImports->SegmentDescriptor.has_value(), "Wasm64 segment-descriptor lowering has no runtime import");
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 segment-descriptor result must be i64");

  const auto* SegmentOp = Context.IR.GetOp<IR::IROp_WasmLoadSegmentDescriptor>(CodeNode);
  Require(SegmentOp != nullptr, "Wasm64 segment-descriptor lowering missing WasmLoadSegmentDescriptor payload");
  const IR::PhysicalRegister Destination = IR::PhysicalRegister(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
          "Wasm64 segment-descriptor result must be allocated to a GPR");

  auto& Function = Context.Function;
  if (Context.PendingCarryInvert) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1 << 29);
    Function.I32Xor();
    Function.LocalSet(WasmNZCVLocal);
    Context.PendingCarryInvert = false;
  }
  if (Context.HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, Context.FastMem);
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
  EmitPublishGuestRIP(Function);

  EmitBeginForeignCall(Function);
  Function.LocalGet(WasmStateParameter);
  EmitValue(Function, Context.IR, SegmentOp->Selector, Context.GuestEntry);
  Function.I32Const(static_cast<std::int32_t>(SegmentOp->SegmentReg));
  Context.CallImport(*Context.SystemImports->SegmentDescriptor);
  Function.LocalSet(WasmArithmeticResultLocal);
  EmitFinishPureForeignCall(Function);

  // The host helper records an x86 synchronous fault before returning zero.
  // Stop this guest instruction before it commits the selector or cached base.
  EmitGuestMemoryFaultCheck(Context);

  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(LocalForRegister(Destination));
}
} // namespace FEXCore::CPU::Wasm64
