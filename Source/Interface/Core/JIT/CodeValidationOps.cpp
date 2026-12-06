// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t RequireCodeValidationImport(const WasmSystemImports* Imports) {
    Require(Imports != nullptr, "Wasm64 ValidateCodeBytes has no system-import table");
    Require(Imports->ValidateCodeBytes.has_value(), "Wasm64 ValidateCodeBytes has no execute-checked helper import");
    return *Imports->ValidateCodeBytes;
  }

  uint32_t CodeValidationDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 ValidateCodeBytes "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed GPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

} // namespace

void EmitValidateCodeBytes(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 ValidateCodeBytes lowering received null IR op");
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 ValidateCodeBytes result must be i64");

  const auto* Op = Context.IR.GetOp<IR::IROp_ValidateCodeBytes>(CodeNode);
  Require(Op != nullptr, "Wasm64 ValidateCodeBytes lowering missing ValidateCodeBytes payload");
  Require(Op->CodeLength >= 1 && Op->CodeLength <= 16,
          "Wasm64 ValidateCodeBytes payload length {} is outside the supported chunk range 1..16", Op->CodeLength);
  const uint32_t Import = RequireCodeValidationImport(Context.SystemImports);
  const uint32_t DestinationLocal = CodeValidationDestinationLocal(CodeNode);

  // The helper performs an execute-checked instruction fetch and returns a
  // mismatch bit. Save it before checking the frame fault record; the IR
  // destination is written only after a normal return, preserving aliases.
  auto& Function = Context.Function;
  Function.LocalGet(WasmStateParameter);
  EmitValue(Function, Context.IR, Op->Address, Context.GuestEntry);
  Function.I64Const(std::bit_cast<int64_t>(Op->ExpectedLow));
  Function.I64Const(std::bit_cast<int64_t>(Op->ExpectedHigh));
  Function.I32Const(Op->CodeLength);
  Context.CallImport(Import);
  Function.LocalSet(WasmMemoryResultLocal);

  EmitGuestMemoryFaultCheck(Context);
  Function.LocalGet(WasmMemoryResultLocal);
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
