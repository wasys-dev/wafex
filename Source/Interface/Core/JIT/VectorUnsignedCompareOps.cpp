// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t ElementBitWidth(IR::OpSize ElementSize) {
    const uint32_t Width = IR::OpSizeAsBits(ElementSize);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64,
            "Wasm64 VUCMPGT supports only 8/16/32/64-bit lanes");
    return Width;
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 VUCMPGT result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 VUCMPGT fixed result FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 VUCMPGT result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitUnsignedGreaterThan(CodeEmitter::FunctionEmitter& Function, uint32_t ElementWidth) {
    switch (ElementWidth) {
    case 8: Function.I8x16GtU(); return;
    case 16: Function.I16x8GtU(); return;
    case 32: Function.I32x4GtU(); return;
    default: Require(false, "Wasm64 VUCMPGT unsigned comparison cannot use {}-bit lanes", ElementWidth); return;
    }
  }

  void Emit64BitLaneMask(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR,
                         IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, uint8_t Lane) {
    Function.I64Const(0);
    EmitFPRValue(Function, IR, Vector1);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 VUCMPGT could not extract left i64 lane {}", Lane);
    EmitFPRValue(Function, IR, Vector2);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 VUCMPGT could not extract right i64 lane {}", Lane);
    Function.I64GtU();
    Function.I64ExtendI32U();
    Function.I64Sub(); // Convert comparison's 0/1 to an all-zero/all-one qword mask.
    Require(Function.I64x2ReplaceLane(Lane), "Wasm64 VUCMPGT could not set i64 result lane {}", Lane);
  }
} // namespace

void EmitVectorUnsignedCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_VUCMPGT, "Wasm64 unsigned vector comparison received an unsupported opcode");
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VUCMPGT supports only 128-bit vectors");
  const uint32_t ElementWidth = ElementBitWidth(IROp->ElementSize);
  const auto* Op = Context.IR.GetOp<IR::IROp_VUCMPGT>(CodeNode);
  const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode);

  if (ElementWidth == 64) {
    // Wasm exposes scalar unsigned i64 comparison. Build each SIMD result lane
    // explicitly; delay the destination write so source aliases remain valid.
    Context.Function.V128Const({});
    Emit64BitLaneMask(Context.Function, Context.IR, Op->Vector1, Op->Vector2, 0);
    Emit64BitLaneMask(Context.Function, Context.IR, Op->Vector1, Op->Vector2, 1);
  } else {
    EmitVectorValue(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry);
    EmitUnsignedGreaterThan(Context.Function, ElementWidth);
  }

  Context.Function.LocalSet(DestinationLocal);
}

} // namespace FEXCore::CPU::Wasm64
