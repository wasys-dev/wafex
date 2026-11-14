// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorSignedWidenShiftDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount,
              "Wasm64 signed-widen-shift allocated FPR result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount,
              "Wasm64 signed-widen-shift fixed FPR result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 signed-widen-shift result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitSignedWidenOpcode(CodeEmitter::FunctionEmitter& Function, IR::OpSize ResultElementSize, bool HighHalf) {
    switch (ResultElementSize) {
    case IR::OpSize::i16Bit:
      if (HighHalf) {
        Function.I16x8ExtendHighI8x16S();
      } else {
        Function.I16x8ExtendLowI8x16S();
      }
      return;
    case IR::OpSize::i32Bit:
      if (HighHalf) {
        Function.I32x4ExtendHighI16x8S();
      } else {
        Function.I32x4ExtendLowI16x8S();
      }
      return;
    case IR::OpSize::i64Bit:
      if (HighHalf) {
        Function.I64x2ExtendHighI32x4S();
      } else {
        Function.I64x2ExtendLowI32x4S();
      }
      return;
    default:
      Require(false, "Wasm64 signed-widen-shift has unsupported result lane width {} bits",
              IR::OpSizeAsBits(ResultElementSize));
      return;
    }
  }

  template<typename OpType, bool HighHalf>
  void EmitVectorSignedWidenShiftImpl(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                                      const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 {} supports only 128-bit results (got {} bits)", Operation, IR::OpSizeAsBits(IROp->Size));
    Require(IROp->ElementSize == IR::OpSize::i16Bit || IROp->ElementSize == IR::OpSize::i32Bit ||
                IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 {} requires an i8/i16/i32 source lane (result ElementSize is {} bits)",
            Operation, IR::OpSizeAsBits(IROp->ElementSize));

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t SourceLaneBits = IR::OpSizeAsBits(IROp->ElementSize) / 2;
    Require(Op->BitShift < SourceLaneBits,
            "Wasm64 {} shift {} is not less than the {}-bit source lane width", Operation, Op->BitShift, SourceLaneBits);

    // Read the full source before writing the destination so tied/post-RA
    // aliases retain the original low or high half through the operation.
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    EmitSignedWidenOpcode(Context.Function, IROp->ElementSize, HighHalf);
    if (Op->BitShift != 0) {
      Context.Function.I32Const(Op->BitShift);
      switch (IROp->ElementSize) {
      case IR::OpSize::i16Bit: Context.Function.I16x8Shl(); break;
      case IR::OpSize::i32Bit: Context.Function.I32x4Shl(); break;
      case IR::OpSize::i64Bit: Context.Function.I64x2Shl(); break;
      default: Require(false, "Wasm64 {} has unsupported result lane width", Operation); return;
      }
    }
    Context.Function.LocalSet(VectorSignedWidenShiftDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorSignedWidenShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSSHLL:
    EmitVectorSignedWidenShiftImpl<IR::IROp_VSSHLL, false>(Context, CodeNode, IROp, "VSSHLL");
    return;
  case IR::IROps::OP_VSSHLL2:
    EmitVectorSignedWidenShiftImpl<IR::IROp_VSSHLL2, true>(Context, CodeNode, IROp, "VSSHLL2");
    return;
  default:
    EmitUnsupported(IROp);
    return;
  }
}
} // namespace FEXCore::CPU::Wasm64
