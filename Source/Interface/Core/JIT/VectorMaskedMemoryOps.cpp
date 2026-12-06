// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorSourceBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (Value.IsImmediate()) {
      // Physical FPR references have no IR header size and use the full local.
      return 128;
    }

    const uint32_t Width = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(Width == 128, "Wasm64 {} {} operand must be a 128-bit vector (got {} bits)", Operation, OperandName, Width);
    return Width;
  }

  std::optional<uint32_t> VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.IsInvalid()) {
      Require(CodeNode->GetUses() == 0, "Wasm64 masked load has an unallocated result with {} live uses", CodeNode->GetUses());
      return std::nullopt;
    }
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 masked load result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 masked load fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 masked load result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitMaskActiveCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Mask,
                               uint32_t ElementWidth, uint8_t Lane) {
    EmitFPRValue(Function, IR, Mask);
    if (ElementWidth == 32) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 masked vector access could not extract i32 mask lane {}", Lane);
      Function.I32Const(31);
      Function.I32ShrU();
      return;
    }

    Require(Function.I64x2ExtractLane(Lane), "Wasm64 masked vector access could not extract i64 mask lane {}", Lane);
    Function.I64Const(63);
    Function.I64ShrU();
    Function.I64Eqz();
    Function.I32Eqz();
  }

  void EmitAddress(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Addr, IR::OrderedNodeWrapper Offset,
                   IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t Lane, uint32_t ElementBytes, uint64_t GuestEntry) {
    EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
    const uint32_t ByteOffset = Lane * ElementBytes;
    if (ByteOffset != 0) {
      Function.I64Const(ByteOffset);
      Function.I64Add();
    }
  }

  void EmitExtractDataLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementWidth, uint8_t Lane) {
    if (ElementWidth == 32) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 masked vector store could not extract i32 data lane {}", Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(Lane), "Wasm64 masked vector store could not extract i64 data lane {}", Lane);
    }
  }

  void EmitReplaceDataLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementWidth, uint8_t Lane) {
    if (ElementWidth == 32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 masked vector load could not replace i32 data lane {}", Lane);
    } else {
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 masked vector load could not replace i64 data lane {}", Lane);
    }
  }

  void EmitMaskedVectorLoad(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Mask,
                            IR::OrderedNodeWrapper Addr, IR::OrderedNodeWrapper Offset, IR::MemOffsetType OffsetType, uint8_t OffsetScale) {
    VectorSourceBitWidth(Context.IR, Mask, "VLoadVectorMasked", "mask");
    const std::optional<uint32_t> DestinationLocal = VectorDestinationLocal(CodeNode);
    const uint32_t ElementWidth = IR::OpSizeAsBits(IROp->ElementSize);
    const uint32_t ElementBytes = ElementWidth / 8;
    const uint32_t LaneCount = 128 / ElementWidth;

    // Masked-off load lanes are zero and must not access their address. Keep
    // the partial result in a local because the void Wasm if-block cannot
    // consume a value from below its block entry stack height.
    Context.Function.V128Const({});
    Context.Function.LocalSet(WasmSystemVectorLocal);
    for (uint32_t Index = 0; Index < LaneCount; ++Index) {
      const auto Lane = static_cast<uint8_t>(Index);
      EmitMaskActiveCondition(Context.Function, Context.IR, Mask, ElementWidth, Lane);
      Context.Function.If();
      Context.Function.LocalGet(WasmSystemVectorLocal);
      EmitAddress(Context.Function, Context.IR, Addr, Offset, OffsetType, OffsetScale, Index, ElementBytes, Context.GuestEntry);
      EmitGuestMemoryLoad(Context, IROp->ElementSize);
      EmitReplaceDataLane(Context.Function, ElementWidth, Lane);
      Context.Function.LocalSet(WasmSystemVectorLocal);
      Context.Function.End();
    }
    if (DestinationLocal) {
      Context.Function.LocalGet(WasmSystemVectorLocal);
      Context.Function.LocalSet(*DestinationLocal);
    }
  }

} // namespace

void EmitVectorMaskedMemory(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 masked vector memory received null IR op");
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 masked vector memory supports only 128-bit vectors");
  Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 masked vector memory supports only "
                                                                                              "32/64-bit lanes");
  const uint32_t ElementWidth = IR::OpSizeAsBits(IROp->ElementSize);
  const uint32_t ElementBytes = ElementWidth / 8;
  const uint32_t LaneCount = 128 / ElementWidth;

  switch (IROp->Op) {
  case IR::IROps::OP_VLOADVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VLoadVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 VLoadVectorMasked missing payload");
    EmitMaskedVectorLoad(Context, CodeNode, IROp, Op->Mask, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale);
    return;
  }
  case IR::IROps::OP_WASMLOADVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmLoadVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 WasmLoadVectorMasked missing payload");
    EmitMaskedVectorLoad(Context, CodeNode, IROp, Op->Mask, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale);
    return;
  }
  case IR::IROps::OP_VSTOREVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VStoreVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 VStoreVectorMasked missing payload");
    VectorSourceBitWidth(Context.IR, Op->Mask, "VStoreVectorMasked", "mask");
    VectorSourceBitWidth(Context.IR, Op->Data, "VStoreVectorMasked", "data");

    for (uint32_t Index = 0; Index < LaneCount; ++Index) {
      const auto Lane = static_cast<uint8_t>(Index);
      EmitMaskActiveCondition(Context.Function, Context.IR, Op->Mask, ElementWidth, Lane);
      Context.Function.If();
      EmitAddress(Context.Function, Context.IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, Index, ElementBytes, Context.GuestEntry);
      EmitFPRValue(Context.Function, Context.IR, Op->Data);
      EmitExtractDataLane(Context.Function, ElementWidth, Lane);
      EmitGuestMemoryStore(Context, IROp->ElementSize);
      Context.Function.End();
    }
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
