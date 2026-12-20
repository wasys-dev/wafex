// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t AbsoluteDifferenceDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 absolute-difference result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed absolute-difference result FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 absolute-difference result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t ResultLaneBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 2 || Bytes == 4 || Bytes == 8, "Wasm64 {} supports 8/16/32-bit source lanes (got result lane width {} bytes)",
            Operation, Bytes);
    return Bytes;
  }

  uint32_t ResultWidthBytes(IR::OpSize Size, const char* Operation) {
    const uint32_t Bytes = IR::OpSizeAsBits(Size) / 8;
    Require(Bytes == 8 || Bytes == 16, "Wasm64 {} supports only 64-bit or 128-bit results", Operation);
    return Bytes;
  }

  void EmitExtendUnsignedHalf(CodeEmitter::FunctionEmitter& Function, uint32_t SourceBytes, bool Upper) {
    switch (SourceBytes) {
    case 1:
      if (Upper) Function.I16x8ExtendHighI8x16U();
      else Function.I16x8ExtendLowI8x16U();
      return;
    case 2:
      if (Upper) Function.I32x4ExtendHighI16x8U();
      else Function.I32x4ExtendLowI16x8U();
      return;
    case 4:
      if (Upper) Function.I64x2ExtendHighI32x4U();
      else Function.I64x2ExtendLowI32x4U();
      return;
    default:
      Require(false, "Wasm64 absolute difference has unsupported source lane width {} bytes", SourceBytes);
      return;
    }
  }

  template<typename OpType>
  void EmitAbsoluteDifference(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Upper, const char* Operation) {
    const uint32_t ResultBytes = ResultLaneBytes(IROp->ElementSize, Operation);
    const uint32_t ResultVectorBytes = ResultWidthBytes(IROp->Size, Operation);
    // The native VUABDL2 implementation selects the high half of a 128-bit
    // source vector and emits a full 128-bit result. A 64-bit result would
    // incorrectly select only the middle of that source vector.
    Require(!Upper || IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} requires a 128-bit result", Operation);
    Require(ResultVectorBytes >= ResultBytes, "Wasm64 {} result lanes exceed its result width", Operation);
    const uint32_t SourceBytes = ResultBytes / 2;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    auto& Function = Context.Function;

    // Unsigned differences of 8/16/32-bit lanes fit without overflow in signed
    // 16/32/64-bit lanes, so extend+sub+abs computes |a - b| in 4 native SIMD ops.
    EmitVectorValue(Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitExtendUnsignedHalf(Function, SourceBytes, Upper);
    EmitVectorValue(Function, Context.IR, Op->Vector2, Context.GuestEntry);
    EmitExtendUnsignedHalf(Function, SourceBytes, Upper);
    switch (ResultBytes) {
    case 2:
      Function.I16x8Sub();
      Function.I16x8Abs();
      break;
    case 4:
      Function.I32x4Sub();
      Function.I32x4Abs();
      break;
    case 8:
      Function.I64x2Sub();
      Function.I64x2Abs();
      break;
    default:
      Require(false, "Wasm64 absolute difference has unsupported result lane width {} bytes", ResultBytes);
      return;
    }
    if (ResultVectorBytes == 8) {
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper 64 bits", Operation);
    }

    Function.LocalSet(AbsoluteDifferenceDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorAbsoluteDifference(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUABDL: EmitAbsoluteDifference<IR::IROp_VUABDL>(Context, CodeNode, IROp, false, "VUABDL"); return;
  case IR::IROps::OP_VUABDL2: EmitAbsoluteDifference<IR::IROp_VUABDL2>(Context, CodeNode, IROp, true, "VUABDL2"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
