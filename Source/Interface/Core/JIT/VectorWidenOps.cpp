// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  enum class WidenHalf : uint8_t {
    Low,
    High,
  };

  uint32_t VectorWidenDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector-widen allocated FPR result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector-widen fixed FPR result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector-widen result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t ValidateVectorWidenSource(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const IR::IROp_Header* IROp, WidenHalf Half) {
    constexpr const char* Operation = "vector widen";
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);

    uint32_t SourceBytes = 16;
    if (!Value.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
      Require(Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit,
              "Wasm64 {} supports only i64/i128 source vectors (got {})", Operation, static_cast<uint8_t>(Header->Size));
      SourceBytes = IR::OpSizeToSize(Header->Size);
    }

    const uint32_t DestinationBytes = IR::OpSizeToSize(IROp->Size);
    const uint32_t RequiredSourceBytes = DestinationBytes / 2 + (Half == WidenHalf::High ? 8 : 0);
    Require(SourceBytes >= RequiredSourceBytes, "Wasm64 {} source has {} bytes but this {}-half {}-byte result requires at least {} source bytes",
            Operation, SourceBytes, Half == WidenHalf::High ? "high" : "low", DestinationBytes, RequiredSourceBytes);
    return SourceBytes;
  }

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the high qword of an i64 vector result", Operation);
  }

  void EmitWidenOpcode(CodeEmitter::FunctionEmitter& Function, IR::OpSize ResultElementSize, bool Signed, WidenHalf Half) {
    switch (ResultElementSize) {
    case IR::OpSize::i16Bit:
      if (Signed) {
        if (Half == WidenHalf::Low) {
          Function.I16x8ExtendLowI8x16S();
        } else {
          Function.I16x8ExtendHighI8x16S();
        }
      } else {
        if (Half == WidenHalf::Low) {
          Function.I16x8ExtendLowI8x16U();
        } else {
          Function.I16x8ExtendHighI8x16U();
        }
      }
      return;
    case IR::OpSize::i32Bit:
      if (Signed) {
        if (Half == WidenHalf::Low) {
          Function.I32x4ExtendLowI16x8S();
        } else {
          Function.I32x4ExtendHighI16x8S();
        }
      } else {
        if (Half == WidenHalf::Low) {
          Function.I32x4ExtendLowI16x8U();
        } else {
          Function.I32x4ExtendHighI16x8U();
        }
      }
      return;
    case IR::OpSize::i64Bit:
      if (Signed) {
        if (Half == WidenHalf::Low) {
          Function.I64x2ExtendLowI32x4S();
        } else {
          Function.I64x2ExtendHighI32x4S();
        }
      } else {
        if (Half == WidenHalf::Low) {
          Function.I64x2ExtendLowI32x4U();
        } else {
          Function.I64x2ExtendHighI32x4U();
        }
      }
      return;
    default: Require(false, "Wasm64 vector widen has unsupported result lane width {} bits", IR::OpSizeAsBits(ResultElementSize)); return;
    }
  }

  template<typename OpType>
  void EmitVectorWiden(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed, WidenHalf Half, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only i64/i128 results (got {} bits)",
            Operation, IR::OpSizeAsBits(IROp->Size));
    Require(IROp->ElementSize == IR::OpSize::i16Bit || IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 {} requires an i8/i16/i32 source lane (result ElementSize is {} bits)", Operation, IR::OpSizeAsBits(IROp->ElementSize));

    // IR's temporary ElementSize argument is stored in Header.ElementSize
    // after widening, so this field describes the result lane width.
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateVectorWidenSource(Context.IR, Op->Vector, IROp, Half);

    EmitFPRValue(Context.Function, Context.IR, Op->Vector);
    EmitWidenOpcode(Context.Function, IROp->ElementSize, Signed, Half);
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitClearUpper64(Context.Function, Operation);
    }
    Context.Function.LocalSet(VectorWidenDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorWiden(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSXTL: EmitVectorWiden<IR::IROp_VSXTL>(Context, CodeNode, IROp, true, WidenHalf::Low, "VSXTL"); return;
  case IR::IROps::OP_VSXTL2: EmitVectorWiden<IR::IROp_VSXTL2>(Context, CodeNode, IROp, true, WidenHalf::High, "VSXTL2"); return;
  case IR::IROps::OP_VUXTL: EmitVectorWiden<IR::IROp_VUXTL>(Context, CodeNode, IROp, false, WidenHalf::Low, "VUXTL"); return;
  case IR::IROps::OP_VUXTL2: EmitVectorWiden<IR::IROp_VUXTL2>(Context, CodeNode, IROp, false, WidenHalf::High, "VUXTL2"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
