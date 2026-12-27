// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t WidenMultiplyDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 widen-multiply result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed widen-multiply result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 widen-multiply result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t ResultLaneBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 2 || Bytes == 4 || Bytes == 8,
            "Wasm64 {} supports 8/16/32-bit source lanes (got result lane width {} bytes)", Operation, Bytes);
    return Bytes;
  }

  IR::PhysicalRegister AllocatedI256WidenMultiplySource(const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, const char* Operation) {
    Require(!Vector.IsInvalid(), "Wasm64 {} received an invalid i256 source", Operation);
    if (!Vector.IsImmediate()) {
      const IR::OpSize SourceSize = IR.GetOp<IR::IROp_Header>(Vector)->Size;
      Require(SourceSize == IR::OpSize::i256Bit, "Wasm64 {} i256 source must be 256 bits (got {} bits)", Operation,
              IR::OpSizeAsBits(SourceSize));
    }

    const IR::PhysicalRegister Register =
      Vector.IsImmediate() ? IR::PhysicalRegister(Vector) : IR::PhysicalRegister(IR.GetNode(Vector));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 source must use an allocated FPR pair", Operation);
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} i256 source FPR {} is out of range", Operation, Register.Reg);
    return Register;
  }

  uint32_t I256WidenMultiplyDestinationLowLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
    return LocalForRegister(Destination);
  }

  uint32_t I256WidenMultiplyDestinationHighLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} i256 result must use an allocated FPR pair", Operation);
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} i256 destination FPR {} is out of range", Operation, Destination.Reg);
    return HighLocalForRegister(Destination);
  }

  void EmitI256WidenMultiplyOperandHalf(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR,
                                        IR::OrderedNodeWrapper Vector, uint32_t Half, const char* Operation) {
    Require(Half < 2, "Wasm64 {} requested invalid i256 source half {}", Operation, Half);
    const IR::PhysicalRegister Register = AllocatedI256WidenMultiplySource(IR, Vector, Operation);
    Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
  }

  void EmitWidenMultiplyInstruction(CodeEmitter::FunctionEmitter& Function, uint32_t ResultBytes, bool Signed, bool Upper,
                                    const char* Operation) {
    switch (ResultBytes) {
    case 2:
      if (Signed) {
        Upper ? Function.I16x8ExtmulHighI8x16S() : Function.I16x8ExtmulLowI8x16S();
      } else {
        Upper ? Function.I16x8ExtmulHighI8x16U() : Function.I16x8ExtmulLowI8x16U();
      }
      return;
    case 4:
      if (Signed) {
        Upper ? Function.I32x4ExtmulHighI16x8S() : Function.I32x4ExtmulLowI16x8S();
      } else {
        Upper ? Function.I32x4ExtmulHighI16x8U() : Function.I32x4ExtmulLowI16x8U();
      }
      return;
    case 8:
      if (Signed) {
        Upper ? Function.I64x2ExtmulHighI32x4S() : Function.I64x2ExtmulLowI32x4S();
      } else {
        Upper ? Function.I64x2ExtmulHighI32x4U() : Function.I64x2ExtmulLowI32x4U();
      }
      return;
    default: Require(false, "Wasm64 {} has unsupported result lane width {} bytes", Operation, ResultBytes); return;
    }
  }

  template<typename OpType>
  void EmitWidenMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed, bool Upper,
                         const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit || IROp->Size == IR::OpSize::i256Bit,
            "Wasm64 {} supports only 128-bit or 256-bit vectors", Operation);

    // IR.json stores result-lane width as ElementSize << 1. Thus i16/i32/i64
    // header widths correspond to i8/i16/i32 source lanes respectively.
    const uint32_t ResultBytes = ResultLaneBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    if (IROp->Size == IR::OpSize::i256Bit) {
      const uint32_t DestinationLowLocal = I256WidenMultiplyDestinationLowLocal(CodeNode, Operation);
      const uint32_t DestinationHighLocal = I256WidenMultiplyDestinationHighLocal(CodeNode, Operation);

      // VSMull/VSMull2 select low/high source lanes within each 128-bit
      // half. Build both result halves before writing either half so tied
      // source/destination allocations remain safe.
      for (uint32_t Half = 0; Half < 2; ++Half) {
        EmitI256WidenMultiplyOperandHalf(Context.Function, Context.IR, Op->Vector1, Half, Operation);
        EmitI256WidenMultiplyOperandHalf(Context.Function, Context.IR, Op->Vector2, Half, Operation);
        EmitWidenMultiplyInstruction(Context.Function, ResultBytes, Signed, Upper, Operation);
      }
      Context.Function.LocalSet(DestinationHighLocal);
      Context.Function.LocalSet(DestinationLowLocal);
      return;
    }

    EmitVectorValue(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry);
    EmitWidenMultiplyInstruction(Context.Function, ResultBytes, Signed, Upper, Operation);

    Context.Function.LocalSet(WidenMultiplyDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorWidenMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUMULL: EmitWidenMultiply<IR::IROp_VUMull>(Context, CodeNode, IROp, false, false, "VUMull"); return;
  case IR::IROps::OP_VSMULL: EmitWidenMultiply<IR::IROp_VSMull>(Context, CodeNode, IROp, true, false, "VSMull"); return;
  case IR::IROps::OP_VUMULL2: EmitWidenMultiply<IR::IROp_VUMull2>(Context, CodeNode, IROp, false, true, "VUMull2"); return;
  case IR::IROps::OP_VSMULL2: EmitWidenMultiply<IR::IROp_VSMull2>(Context, CodeNode, IROp, true, true, "VSMull2"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
