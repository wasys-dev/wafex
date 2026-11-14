// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorNarrowDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector narrow "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitNarrowInstruction(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, bool SignedToUnsigned) {
    switch (ElementSize) {
    case IR::OpSize::i8Bit:
      if (SignedToUnsigned) {
        Function.I8x16NarrowI16x8U();
      } else {
        Function.I8x16NarrowI16x8S();
      }
      return;
    case IR::OpSize::i16Bit:
      if (SignedToUnsigned) {
        Function.I16x8NarrowI32x4U();
      } else {
        Function.I16x8NarrowI32x4S();
      }
      return;
    default: Require(false, "Wasm64 vector narrow requires 8-bit or 16-bit result lanes"); return;
    }
  }

  void EmitVectorNarrowPair64(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper VectorLower,
                              IR::OrderedNodeWrapper VectorUpper, bool SignedToUnsigned, const char* Operation) {
    if (!VectorLower.IsImmediate()) {
      const IR::OpSize LowerSize = Context.IR.GetOp<IR::IROp_Header>(VectorLower)->Size;
      Require(LowerSize == IR::OpSize::i64Bit || LowerSize == IR::OpSize::i128Bit,
              "Wasm64 {} i64 lowering requires a 64/128-bit lower source register", Operation);
    }
    if (!VectorUpper.IsImmediate()) {
      const IR::OpSize UpperSize = Context.IR.GetOp<IR::IROp_Header>(VectorUpper)->Size;
      Require(UpperSize == IR::OpSize::i64Bit || UpperSize == IR::OpSize::i128Bit,
              "Wasm64 {} i64 lowering requires a 64/128-bit upper source register", Operation);
    }

    const uint32_t DestinationLocal = VectorNarrowDestinationLocal(CodeNode);

    // MMX packs only four source elements from each operand. The v128 narrow
    // instructions consume eight source lanes, so clear each source's high
    // 64 bits before narrowing to keep its unused lanes from contributing.
    EmitFPRValue(Context.Function, Context.IR, VectorLower);
    Context.Function.I64Const(0);
    Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear lower-source MMX high bits", Operation);
    EmitFPRValue(Context.Function, Context.IR, VectorUpper);
    Context.Function.I64Const(0);
    Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear upper-source MMX high bits", Operation);
    EmitNarrowInstruction(Context.Function, IROp->ElementSize, SignedToUnsigned);

    // Each source contributes exactly 32 useful result bits: four bytes for
    // PACK*WB or two words for PACK*DW. Store the intermediate v128 only
    // after both sources have been consumed, which permits destination/source
    // aliases. Then compact the useful halves into the MMX result's low qword.
    Context.Function.LocalTee(DestinationLocal);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 {} could not extract lower MMX pack result", Operation);
    Context.Function.I64Const(0xffff'ffffLL);
    Context.Function.I64And();
    Context.Function.LocalSet(WasmScratchLocal0);

    Context.Function.LocalGet(DestinationLocal);
    Require(Context.Function.I64x2ExtractLane(1), "Wasm64 {} could not extract upper MMX pack result", Operation);
    Context.Function.I64Const(0xffff'ffffLL);
    Context.Function.I64And();
    Context.Function.I64Const(32);
    Context.Function.I64Shl();
    Context.Function.LocalGet(WasmScratchLocal0);
    Context.Function.I64Or();
    Context.Function.LocalSet(WasmScratchLocal1);

    Context.Function.V128Const({});
    Context.Function.LocalGet(WasmScratchLocal1);
    Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 {} could not build the low 64-bit MMX pack result", Operation);
    Context.Function.LocalSet(DestinationLocal);
  }

  template<typename OpType>
  void EmitVectorNarrowPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool SignedToUnsigned, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64-bit MMX or 128-bit vectors",
            Operation);
    Require(IROp->ElementSize == IR::OpSize::i8Bit || IROp->ElementSize == IR::OpSize::i16Bit,
            "Wasm64 {} supports only 8-bit or 16-bit result lanes", Operation);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitVectorNarrowPair64(Context, CodeNode, IROp, Op->VectorLower, Op->VectorUpper, SignedToUnsigned, Operation);
      return;
    }

    // The Wasm narrow instructions concatenate the saturated lanes from their
    // first and second operands. Keep both values on the stack before writing
    // the destination so post-RA source/destination aliases remain safe.
    EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
    EmitNarrowInstruction(Context.Function, IROp->ElementSize, SignedToUnsigned);
    Context.Function.LocalSet(VectorNarrowDestinationLocal(CodeNode));
  }

  void EmitVectorNarrowSingle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VSQXTN";
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64-bit or 128-bit vectors", Operation);
    Require(IROp->ElementSize == IR::OpSize::i8Bit || IROp->ElementSize == IR::OpSize::i16Bit,
            "Wasm64 {} currently supports only 16-to-8 and 32-to-16-bit narrowing", Operation);

    const auto* Op = Context.IR.GetOp<IR::IROp_VSQXTN>(CodeNode);
    if (!Op->Vector.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Op->Vector)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit, "Wasm64 {} requires a 64/128-bit source vector", Operation);
      Require(static_cast<uint8_t>(SourceSize) >= static_cast<uint8_t>(IROp->Size),
              "Wasm64 {} source is narrower than its result register size", Operation);
    }

    const uint32_t DestinationLocal = VectorNarrowDestinationLocal(CodeNode);

    // Read and normalize the complete source before committing the result so
    // post-RA source/destination aliases are safe. For a 64-bit logical vector,
    // VSQXTN consumes only the low qword even when its source local is v128.
    EmitFPRValue(Context.Function, Context.IR, Op->Vector);
    if (IROp->Size == IR::OpSize::i64Bit) {
      Context.Function.I64Const(0);
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear unused source lanes", Operation);
    }

    // WebAssembly's signed narrow instruction concatenates both operands.
    // VSQXTN only writes the bottom half, so the second operand is zero. This
    // also clears the upper 64 bits required by the FEX result convention.
    Context.Function.V128Const({});
    EmitNarrowInstruction(Context.Function, IROp->ElementSize, false);
    Context.Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitVectorNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSQXTN: EmitVectorNarrowSingle(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VSQXTNPAIR: EmitVectorNarrowPair<IR::IROp_VSQXTNPair>(Context, CodeNode, IROp, false, "VSQXTNPair"); return;
  case IR::IROps::OP_VSQXTUNPAIR: EmitVectorNarrowPair<IR::IROp_VSQXTUNPair>(Context, CodeNode, IROp, true, "VSQXTUNPair"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
