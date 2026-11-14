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

  void EmitSourceLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint64_t GuestEntry,
                      uint32_t SourceBytes, uint8_t Lane) {
    EmitVectorValue(Function, IR, Vector, GuestEntry);
    switch (SourceBytes) {
    case 1: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not extract byte absolute-difference lane {}", Lane); break;
    case 2: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not extract 16-bit absolute-difference lane {}", Lane); break;
    case 4: Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract 32-bit absolute-difference lane {}", Lane); break;
    default: Require(false, "Wasm64 absolute difference has unsupported source lane width {} bytes", SourceBytes); return;
    }
    // The scalar lane extracts are i32 bit patterns. Widen unsigned so the
    // 32-bit case retains the full 0..UINT32_MAX range before subtraction.
    Function.I64ExtendI32U();
  }

  void EmitAbsoluteDifference(CodeEmitter::FunctionEmitter& Function, uint32_t SourceBytes) {
    // Compute |A-B| in signed i64. The source values are at most 32 bits, so
    // the signed difference cannot overflow. (D ^ (D >> 63)) - (D >> 63)
    // implements a branch-free absolute value for that range.
    Function.I64Sub();
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(63);
    Function.I64ShrS();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Xor();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(63);
    Function.I64ShrS();
    Function.I64Sub();
    if (SourceBytes < 4) {
      // Keep the result in the scalar type accepted by i16/i32 replace-lane.
      Function.I32WrapI64();
    }
  }

  void EmitResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t ResultBytes, uint8_t Lane) {
    switch (ResultBytes) {
    case 2: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not replace 16-bit absolute-difference lane {}", Lane); return;
    case 4: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not replace 32-bit absolute-difference lane {}", Lane); return;
    case 8: Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not replace 64-bit absolute-difference lane {}", Lane); return;
    default: Require(false, "Wasm64 absolute difference has unsupported result lane width {} bytes", ResultBytes); return;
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
    const uint32_t LaneCount = ResultVectorBytes / ResultBytes;
    const uint32_t SourceLaneBase = Upper ? LaneCount : 0;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    // Seed all unused high result bits with zero. Sources are consumed before
    // the destination write, so either input may alias the result local.
    Context.Function.V128Const(std::array<uint8_t, 16> {});
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      const uint8_t SourceLane = static_cast<uint8_t>(SourceLaneBase + Lane);
      EmitSourceLane(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry, SourceBytes, SourceLane);
      EmitSourceLane(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry, SourceBytes, SourceLane);
      EmitAbsoluteDifference(Context.Function, SourceBytes);
      EmitResultLane(Context.Function, ResultBytes, Lane);
    }

    Context.Function.LocalSet(AbsoluteDifferenceDestinationLocal(CodeNode));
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
