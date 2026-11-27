// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
void EmitProcessorInfo(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(Context.SystemImports != nullptr, "Wasm64 ProcessorID lowering has no system imports");
  Require(Context.SystemImports->ProcessorID.has_value(), "Wasm64 ProcessorID lowering has no ProcessorID import");
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 ProcessorID IR result must be i64");

  const IR::PhysicalRegister Destination = IR::PhysicalRegister(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 ProcessorID output "
                                                                                                               "must be allocated to a "
                                                                                                               "GPR");
  const std::uint32_t DestinationLocal = LocalForRegister(Destination);

  auto& Function = Context.Function;
  EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
  EmitPublishGuestRIP(Function);

  EmitBeginForeignCall(Function);
  Function.LocalGet(WasmStateParameter);
  Function.Call(*Context.SystemImports->ProcessorID);
  Function.LocalSet(WasmArithmeticResultLocal);
  EmitFinishForeignCall(Function, Context.UsedRegisters);

  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
