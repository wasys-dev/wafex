// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorBitMaskDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 VSignBitMask result must use a GPR local");
    return LocalForRegister(Destination);
  }

  uint32_t LaneBytes(IR::OpSize LaneSize) {
    const uint32_t Bytes = static_cast<uint8_t>(LaneSize);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8,
            "Wasm64 VSignBitMask supports only 8/16/32/64-bit lanes (got {} bytes)", Bytes);
    return Bytes;
  }

  void EmitBitmaskInstruction(CodeEmitter::FunctionEmitter& Function, uint32_t Bytes) {
    switch (Bytes) {
    case 1: Function.I8x16Bitmask(); return;
    case 2: Function.I16x8Bitmask(); return;
    case 4: Function.I32x4Bitmask(); return;
    case 8: Function.I64x2Bitmask(); return;
    default: Require(false, "unreachable Wasm64 VSignBitMask lane size {}", Bytes); return;
    }
  }

  IR::PhysicalRegister VectorBitMaskAllocatedSourceRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
    Require(!Value.IsInvalid(), "Wasm64 VSignBitMask received an invalid FPR source");
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 i256 VSignBitMask source must use an allocated FPR pair");
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 i256 VSignBitMask allocated FPR {} is out of range", Register.Reg);
    return Register;
  }
} // namespace

void EmitVectorBitMask(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 VSignBitMask result must be i32");

  const auto* Op = Context.IR.GetOp<IR::IROp_VSignBitMask>(CodeNode);
  Require(Op->VectorSize == IR::OpSize::i64Bit || Op->VectorSize == IR::OpSize::i128Bit ||
            Op->VectorSize == IR::OpSize::i256Bit,
          "Wasm64 VSignBitMask supports only 64-bit, 128-bit, or 256-bit sources");
  const uint32_t SourceBits = IR::OpSizeAsBits(Op->VectorSize);
  const uint32_t BytesPerLane = LaneBytes(Op->LaneSize);
  const uint32_t LaneBits = BytesPerLane * 8;
  Require(LaneBits <= SourceBits, "Wasm64 VSignBitMask lane size exceeds source vector size");

  // Z2-w300: Algebraic SIMD identity: bitmask(vcmpltz(v, B)) == bitmask(v, B)
  // for all B in {1,2,4,8} and widths {64,128,256}. Bypass OP_VCMPLTZ when
  // its result feeds VSignBitMask immediately (same block, adjacent node) and
  // its source register matches the live SSA operand without clobbering.
  // Safe fail-closed guard: only bypass when VCMPLTZ is the exact preceding
  // IR node (CodeNode ID == MaskSource ID + 1 via WrapNode, which guarantees
  // zero intervening writes to v's physical register post-RA).
  IR::OrderedNodeWrapper MaskSource = Op->Vector;
  if (!MaskSource.IsInvalid() && !MaskSource.IsImmediate()) {
    const auto* PrevHeader = Context.IR.GetOp<IR::IROp_Header>(MaskSource);
    const uint32_t CurId = Context.IR.WrapNode(CodeNode).ID().Value;
    const uint32_t SrcId = MaskSource.ID().Value;
    if (PrevHeader != nullptr && PrevHeader->Op == IR::IROps::OP_VCMPLTZ &&
        PrevHeader->ElementSize == Op->LaneSize && PrevHeader->Size == Op->VectorSize &&
        CurId > SrcId && (CurId - SrcId) == 1u) {
      const auto* LtZero = Context.IR.GetOp<IR::IROp_VCMPLTZ>(MaskSource);
      if (LtZero != nullptr && !LtZero->Vector.IsInvalid() && !LtZero->Vector.IsImmediate()) {
        MaskSource = LtZero->Vector;
      }
    }
  }

  if (Op->VectorSize == IR::OpSize::i256Bit) {
    const IR::PhysicalRegister SourceRegister = VectorBitMaskAllocatedSourceRegister(Context.IR, MaskSource);
    const uint32_t LowLocal = LocalForRegister(SourceRegister);
    const uint32_t HighLocal = HighLocalForRegister(SourceRegister);

    Context.Function.LocalGet(LowLocal);
    EmitBitmaskInstruction(Context.Function, BytesPerLane);

    Context.Function.LocalGet(HighLocal);
    EmitBitmaskInstruction(Context.Function, BytesPerLane);
    const uint32_t LanesPerHalf = 128 / LaneBits;
    Context.Function.I32Const(static_cast<int32_t>(LanesPerHalf));
    Context.Function.I32Shl();
    Context.Function.I32Or();
  } else {
    EmitFPRValue(Context.Function, Context.IR, MaskSource);
    EmitBitmaskInstruction(Context.Function, BytesPerLane);

    // Wasm bitmask instructions operate on all 128 bits. A 64-bit guest
    // source has only half as many lanes, so clear bits from the unused half.
    if (Op->VectorSize == IR::OpSize::i64Bit) {
      const uint32_t LaneCount = SourceBits / LaneBits;
      const uint32_t ResultMask = (uint32_t {1} << LaneCount) - 1;
      Context.Function.I32Const(static_cast<int32_t>(ResultMask));
      Context.Function.I32And();
    }
  }
  Context.Function.I64ExtendI32U();
  Context.Function.LocalSet(VectorBitMaskDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
