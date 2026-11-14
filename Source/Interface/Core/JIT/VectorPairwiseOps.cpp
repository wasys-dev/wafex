// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t PairwiseDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 VAddP result must "
                                                                                                                 "use an allocated or "
                                                                                                                 "fixed FPR local");
    return LocalForRegister(Destination);
  }

  uint32_t ElementWidthBits(IR::OpSize ElementSize) {
    const uint32_t Width = IR::OpSizeAsBits(ElementSize);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64, "Wasm64 VAddP supports only 8/16/32/64-bit elements (got {} bits)", Width);
    return Width;
  }

  void EmitExtractLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Lane) {
    switch (Width) {
    case 8: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not encode VAddP i8 lane extraction"); return;
    case 16: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not encode VAddP i16 lane extraction"); return;
    case 32: Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not encode VAddP i32 lane extraction"); return;
    case 64: Require(Function.I64x2ExtractLane(Lane), "Wasm64 could not encode VAddP i64 lane extraction"); return;
    default: Require(false, "unreachable VAddP element width {}", Width); return;
    }
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Lane) {
    switch (Width) {
    case 8: Require(Function.I8x16ReplaceLane(Lane), "Wasm64 could not encode VAddP i8 lane replacement"); return;
    case 16: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not encode VAddP i16 lane replacement"); return;
    case 32: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not encode VAddP i32 lane replacement"); return;
    case 64: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not encode VAddP i64 lane replacement"); return;
    default: Require(false, "unreachable VAddP element width {}", Width); return;
    }
  }

  void EmitLaneAdd(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
    if (Width == 64) {
      Function.I64Add();
    } else {
      // The lane replacement truncates the wrapped i32 result to 8/16/32 bits.
      Function.I32Add();
    }
  }
} // namespace

void EmitVectorPairwise(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 VAddP supports only 64-bit or 128-bit vectors");

  const uint32_t RegisterWidth = IR::OpSizeAsBits(IROp->Size);
  const uint32_t ElementWidth = ElementWidthBits(IROp->ElementSize);
  Require(ElementWidth * 2 <= RegisterWidth, "Wasm64 VAddP needs at least two {}-bit lanes in each {}-bit input", ElementWidth, RegisterWidth);

  const auto* Op = Context.IR.GetOp<IR::IROp_VAddP>(CodeNode);
  const uint32_t DestinationLocal = PairwiseDestinationLocal(CodeNode);
  const uint32_t LaneCount = RegisterWidth / ElementWidth;
  const uint32_t PairsPerInput = LaneCount / 2;
  auto& Function = Context.Function;

  // Start with zero so an i64 result has the native ADDP D-register behavior:
  // its upper 64 bits are cleared. Keep the partial result on the Wasm stack
  // until both input vectors have been fully read, which also handles tied
  // destination/source physical registers.
  Function.V128Const({});
  for (uint32_t ResultLane = 0; ResultLane < LaneCount; ++ResultLane) {
    const bool FromUpper = ResultLane >= PairsPerInput;
    const auto Source = FromUpper ? Op->VectorUpper : Op->VectorLower;
    const uint8_t PairLane = static_cast<uint8_t>((ResultLane % PairsPerInput) * 2);

    EmitFPRValue(Function, Context.IR, Source);
    EmitExtractLane(Function, ElementWidth, PairLane);
    EmitFPRValue(Function, Context.IR, Source);
    EmitExtractLane(Function, ElementWidth, static_cast<uint8_t>(PairLane + 1));
    EmitLaneAdd(Function, ElementWidth);
    EmitReplaceLane(Function, ElementWidth, static_cast<uint8_t>(ResultLane));
  }

  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
