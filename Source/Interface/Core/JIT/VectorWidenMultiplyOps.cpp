// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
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

  void EmitSourceLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector,
                      uint64_t GuestEntry, uint32_t SourceBytes, uint8_t Lane, bool Signed) {
    EmitVectorValue(Function, IR, Vector, GuestEntry);
    switch (SourceBytes) {
    case 1: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not extract 8-bit widen-multiply lane {}", Lane); break;
    case 2: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not extract 16-bit widen-multiply lane {}", Lane); break;
    case 4: Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract 32-bit widen-multiply lane {}", Lane); break;
    default: Require(false, "Wasm64 widen-multiply has unsupported source lane width {} bytes", SourceBytes); return;
    }

    // Lane extraction yields i32 for 8/16/32-bit lanes. The multiply is i64;
    // zero extension handles unsigned operations, while shifts sign-extend the
    // requested low source bits for signed operations.
    Function.I64ExtendI32U();
    if (Signed) {
      const int64_t Shift = static_cast<int64_t>(64 - SourceBytes * 8);
      Function.I64Const(Shift);
      Function.I64Shl();
      Function.I64Const(Shift);
      Function.I64ShrS();
    }
  }

  void EmitReplaceResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t ResultBytes, uint8_t Lane) {
    switch (ResultBytes) {
    case 2:
      Function.I32WrapI64();
      Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not replace 16-bit widen-multiply result lane {}", Lane);
      return;
    case 4:
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not replace 32-bit widen-multiply result lane {}", Lane);
      return;
    case 8: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not replace 64-bit widen-multiply result lane {}", Lane); return;
    default: Require(false, "Wasm64 widen-multiply has unsupported result lane width {} bytes", ResultBytes); return;
    }
  }

  template<typename OpType>
  void EmitWidenMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed, bool Upper,
                        const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);

    // IR.json stores result-lane width as ElementSize << 1. Thus i16/i32/i64
    // header widths correspond to i8/i16/i32 source lanes respectively.
    const uint32_t ResultBytes = ResultLaneBytes(IROp->ElementSize, Operation);
    const uint32_t SourceBytes = ResultBytes / 2;
    const uint32_t LaneCount = 16 / ResultBytes;
    const uint32_t SourceLaneBase = Upper ? LaneCount : 0;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    constexpr std::array<uint8_t, 16> ZeroVector {};

    Context.Function.V128Const(ZeroVector);
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      const uint8_t SourceLane = static_cast<uint8_t>(SourceLaneBase + Lane);
      EmitSourceLane(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry, SourceBytes, SourceLane, Signed);
      EmitSourceLane(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry, SourceBytes, SourceLane, Signed);
      Context.Function.I64Mul();
      EmitReplaceResultLane(Context.Function, ResultBytes, Lane);
    }

    // Read every source lane before storing the destination so FPR aliasing is
    // safe for either input, including the upper-half forms.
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
