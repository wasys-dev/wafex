// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
void EmitProcessorInfo(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 ProcessorID lowering received null IR op");
  Require(Context.SystemImports != nullptr, "Wasm64 ProcessorID lowering has no system imports");
  Require(Context.SystemImports->ProcessorID.has_value(), "Wasm64 ProcessorID lowering has no ProcessorID import");
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 ProcessorID IR result must be i64");

  const IR::PhysicalRegister Destination = IR::PhysicalRegister(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 ProcessorID output "
                                                                                                               "must be allocated to a "
                                                                                                               "GPR");
  const std::uint32_t DestinationLocal = LocalForRegister(Destination);

  auto& Function = Context.Function;
  if (Context.PendingCarryInvert) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1 << 29);
    Function.I32Xor();
    Function.LocalSet(WasmNZCVLocal);
    Context.PendingCarryInvert = false;
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
  EmitPublishGuestRIP(Function);

  EmitBeginForeignCall(Function);
  Function.LocalGet(WasmStateParameter);
  Context.CallImport(*Context.SystemImports->ProcessorID);
  Function.LocalSet(WasmArithmeticResultLocal);
  EmitFinishPureForeignCall(Function);

  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
