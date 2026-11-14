// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitSelectedBitMask(CodeEmitter::FunctionEmitter& Function, uint32_t Bit) {
    Function.I64Const(0);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(Bit);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Sub();
  }

  uint32_t CarrylessDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 PCLMUL result "
                                                                                                                 "must use an allocated or "
                                                                                                                 "fixed FPR local");
    return LocalForRegister(Destination);
  }
} // namespace

void EmitCarrylessMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_PCLMUL, "Wasm64 carryless multiply received unexpected IR opcode {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 PCLMUL supports only 128-bit vectors");

  const auto* Op = Context.IR.GetOp<IR::IROp_PCLMUL>(CodeNode);
  const uint8_t Source1Lane = Op->Selector & 1;
  const uint8_t Source2Lane = (Op->Selector >> 4) & 1;
  const uint32_t DestinationLocal = CarrylessDestinationLocal(CodeNode);
  auto& Function = Context.Function;

  // Capture both selected lanes before constructing the result so the output
  // can share a local with either input vector.
  EmitVectorValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
  Require(Function.I64x2ExtractLane(Source1Lane), "Wasm64 PCLMUL could not extract the selected Src1 lane");
  Function.LocalSet(WasmScratchLocal0);
  EmitVectorValue(Function, Context.IR, Op->Src2, Context.GuestEntry);
  Require(Function.I64x2ExtractLane(Source2Lane), "Wasm64 PCLMUL could not extract the selected Src2 lane");
  Function.LocalSet(WasmScratchLocal1);

  Function.I64Const(0);
  Function.LocalSet(WasmScratchLocal2);
  Function.I64Const(0);
  Function.LocalSet(WasmArithmeticResultLocal);

  // In GF(2), each set bit in the right operand contributes a shifted copy
  // of the left operand. Split each contribution at bit 64 to form the full
  // 128-bit product without an integer multiply or a shift by the word width.
  for (uint32_t Bit = 0; Bit < 64; ++Bit) {
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(Bit);
    Function.I64Shl();
    EmitSelectedBitMask(Function, Bit);
    Function.I64And();
    Function.I64Xor();
    Function.LocalSet(WasmScratchLocal2);

    if (Bit != 0) {
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(64 - Bit);
      Function.I64ShrU();
      EmitSelectedBitMask(Function, Bit);
      Function.I64And();
      Function.I64Xor();
      Function.LocalSet(WasmArithmeticResultLocal);
    }
  }

  Function.V128Const({});
  Function.LocalGet(WasmScratchLocal2);
  Require(Function.I64x2ReplaceLane(0), "Wasm64 PCLMUL could not install the low product lane");
  Function.LocalGet(WasmArithmeticResultLocal);
  Require(Function.I64x2ReplaceLane(1), "Wasm64 PCLMUL could not install the high product lane");
  Function.LocalSet(DestinationLocal);
}

} // namespace FEXCore::CPU::Wasm64
