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

  template<typename OpType>
  void EmitWidenMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed, bool Upper,
                         const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);

    // IR.json stores result-lane width as ElementSize << 1. Thus i16/i32/i64
    // header widths correspond to i8/i16/i32 source lanes respectively.
    const uint32_t ResultBytes = ResultLaneBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    EmitVectorValue(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry);

    switch (ResultBytes) {
    case 2:
      if (Signed) {
        Upper ? Context.Function.I16x8ExtmulHighI8x16S() : Context.Function.I16x8ExtmulLowI8x16S();
      } else {
        Upper ? Context.Function.I16x8ExtmulHighI8x16U() : Context.Function.I16x8ExtmulLowI8x16U();
      }
      break;
    case 4:
      if (Signed) {
        Upper ? Context.Function.I32x4ExtmulHighI16x8S() : Context.Function.I32x4ExtmulLowI16x8S();
      } else {
        Upper ? Context.Function.I32x4ExtmulHighI16x8U() : Context.Function.I32x4ExtmulLowI16x8U();
      }
      break;
    case 8:
      if (Signed) {
        Upper ? Context.Function.I64x2ExtmulHighI32x4S() : Context.Function.I64x2ExtmulLowI32x4S();
      } else {
        Upper ? Context.Function.I64x2ExtmulHighI32x4U() : Context.Function.I64x2ExtmulLowI32x4U();
      }
      break;
    default:
      Require(false, "Wasm64 {} has unsupported result lane width {} bytes", Operation, ResultBytes);
      return;
    }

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
