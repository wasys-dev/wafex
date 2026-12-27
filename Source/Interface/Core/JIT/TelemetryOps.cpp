// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
void EmitTelemetrySetValue(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header*) {
  Require(Context.SystemImports != nullptr, "Wasm64 telemetry lowering has no system imports");
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (!Context.SystemImports->TelemetrySetValue.has_value()) {
    return;
  }
#endif
  Require(Context.SystemImports->TelemetrySetValue.has_value(), "Wasm64 telemetry lowering has no runtime import");

  const auto* Op = Context.IR.GetOp<IR::IROp_TelemetrySetValue>(CodeNode);
  Require(Op != nullptr, "Wasm64 telemetry lowering missing TelemetrySetValue payload");
  Require(!Op->Value.IsInvalid(), "Wasm64 telemetry lowering received invalid value operand");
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
  EmitValue(Function, Context.IR, Op->Value, Context.GuestEntry);
  Function.I32Const(static_cast<std::int32_t>(Op->TelemetryValueIndex));
  Context.CallImport(*Context.SystemImports->TelemetrySetValue);
  EmitFinishPureForeignCall(Function);

  EmitGuestMemoryFaultCheck(Context);
}
} // namespace FEXCore::CPU::Wasm64
