// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "Interface/Core/Helpers/SoftFloat.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitX87FloatToInteger(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize,
                           IR::OpSize DestinationSize, bool Truncate) {
  Require(SourceSize == IR::OpSize::i32Bit || SourceSize == IR::OpSize::i64Bit,
          "Wasm64 reduced x87 float-to-integer supports only f32/f64 sources");
  Require(DestinationSize == IR::OpSize::i16Bit || DestinationSize == IR::OpSize::i32Bit || DestinationSize == IR::OpSize::i64Bit,
          "Wasm64 reduced x87 float-to-integer supports only i16/i32/i64 destinations");
  Require(Context.SystemImports != nullptr, "Wasm64 reduced x87 float-to-integer has no system imports");
  Require(Context.SystemImports->SoftFloatConvert.has_value(), "Wasm64 reduced x87 float-to-integer has no SoftFloatConvert import");
  Require(Context.SystemImports->SoftFloatToInteger.has_value(), "Wasm64 reduced x87 float-to-integer has no SoftFloatToInteger import");

  const IR::PhysicalRegister Destination {CodeNode};
  Require(!Destination.IsInvalid(), "Wasm64 reduced x87 float-to-integer has an invalid destination register");
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
          "Wasm64 reduced x87 float-to-integer result must use an allocated or fixed GPR local");
  const uint32_t DestinationLocal = LocalForRegister(Destination);
  const uint32_t Width = IR::OpSizeAsBits(DestinationSize);
  const WasmSoftFloatConversion Conversion = SourceSize == IR::OpSize::i32Bit ? WasmSoftFloatConversion::FromFloat32
                                                                               : WasmSoftFloatConversion::FromFloat64;
  auto& Function = Context.Function;

  // Capture the source before materializing guest registers. The shared system
  // vector local then carries the source through the first foreign call and the
  // resulting F80 through the second one.
  EmitFPRValue(Function, Context.IR, Scalar);
  Function.LocalSet(WasmSystemVectorLocal);

  if (Context.PendingCarryInvert) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1 << 29);
    Function.I32Xor();
    Function.LocalSet(WasmNZCVLocal);
    Context.PendingCarryInvert = false;
  }
  EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
  EmitPublishGuestRIP(Function);
  EmitBeginForeignCall(Function);
  Function.LocalGet(WasmStateParameter);
  Function.I32Const(static_cast<int32_t>(Conversion));
  Function.LocalGet(WasmSystemVectorLocal);
  Context.CallImport(*Context.SystemImports->SoftFloatConvert);
  Function.LocalSet(WasmSystemVectorLocal);
  EmitFinishPureForeignCall(Function);

  // Guest locals are unchanged since the materialize above (EmitFinishPureForeignCall
  // returns early if a signal modified Frame->State).
  EmitPublishGuestRIP(Function);
  EmitBeginForeignCall(Function);
  Function.LocalGet(WasmStateParameter);
  Function.I32Const(static_cast<int32_t>(Width));
  Function.I32Const(Truncate ? 1 : 0);
  Function.LocalGet(WasmSystemVectorLocal);
  Context.CallImport(*Context.SystemImports->SoftFloatToInteger);
  Function.LocalSet(WasmArithmeticResultLocal);
  EmitFinishPureForeignCall(Function);

  // FEX's x87 helper returns an i64 ABI value. This IR defines only the low
  // destination-width bits, so clear the upper bits after the foreign
  // call's signal-generation check has completed.
  Function.LocalGet(WasmArithmeticResultLocal);
  if (DestinationSize != IR::OpSize::i64Bit) {
    const uint64_t Mask = DestinationSize == IR::OpSize::i16Bit ? UINT64_C(0xffff) : UINT64_C(0xffff'ffff);
    Function.I64Const(static_cast<int64_t>(Mask));
    Function.I64And();
  }
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
