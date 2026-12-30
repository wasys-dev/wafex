// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  bool IsSupportedLaneSize(IR::OpSize ElementSize) {
    switch (ElementSize) {
    case IR::OpSize::i8Bit:
    case IR::OpSize::i16Bit:
    case IR::OpSize::i32Bit:
    case IR::OpSize::i64Bit: return true;
    default: return false;
    }
  }

  bool NormalizeSignControl(IR::IREmitter* IREmit, IR::IRListView& CurrentIR,
                            IR::Ref ShiftRightNode, IR::Ref& RestoredWriteCursor) {
    const auto* ShiftRightHeader = CurrentIR.GetOp<IR::IROp_Header>(ShiftRightNode);
    if (ShiftRightHeader->Op != IR::OP_VSRSHR || ShiftRightHeader->Size != IR::OpSize::i128Bit ||
        !IsSupportedLaneSize(ShiftRightHeader->ElementSize)) {
      return false;
    }

    const auto* ShiftRight = CurrentIR.GetOp<IR::IROp_VSRSHR>(ShiftRightNode);
    if (ShiftRight->Vector.IsInvalid() || !ShiftRight->Vector.IsPointer()) {
      return false;
    }

    const IR::Ref ShiftLeftNode = CurrentIR.GetNode(ShiftRight->Vector);
    const auto* ShiftLeftHeader = CurrentIR.GetOp<IR::IROp_Header>(ShiftLeftNode);
    if (ShiftLeftHeader->Op != IR::OP_VSQSHL || ShiftLeftHeader->Size != ShiftRightHeader->Size ||
        ShiftLeftHeader->ElementSize != ShiftRightHeader->ElementSize) {
      return false;
    }

    const uint8_t ExpectedShift =
      static_cast<uint8_t>(IR::OpSizeAsBits(ShiftRightHeader->ElementSize) - 1);
    const auto* ShiftLeft = CurrentIR.GetOp<IR::IROp_VSQSHL>(ShiftLeftNode);
    if (ShiftRight->BitShift != ExpectedShift || ShiftLeft->BitShift != ExpectedShift ||
        ShiftLeft->Vector.IsInvalid() || !ShiftLeft->Vector.IsPointer()) {
      return false;
    }

    const IR::Ref Source = CurrentIR.GetNode(ShiftLeft->Vector);
    const IR::OpSize RegisterSize = ShiftRightHeader->Size;
    const IR::OpSize ElementSize = ShiftRightHeader->ElementSize;

    // Insert the replacement at the old result's definition point so it
    // dominates every use that ReplaceUsesWithAfter updates below.
    IREmit->SetWriteCursorBefore(ShiftRightNode);
    const IR::Ref Zero = IREmit->_VectorImm(RegisterSize, ElementSize, 0).Node;
    const IR::Ref NegativeMask = IREmit->_VCMPGT(RegisterSize, ElementSize, Zero, Source).Node;
    const IR::Ref PositiveMask = IREmit->_VCMPGT(RegisterSize, ElementSize, Source, Zero).Node;
    const IR::Ref SignControl = IREmit->_VSub(RegisterSize, ElementSize, NegativeMask, PositiveMask).Node;

    // VCMPGT produces all-ones for true. Therefore (-1 - 0), (0 - 0), and
    // (0 - -1) yield the required per-lane values -1, 0, and +1.
    IREmit->ReplaceUsesWithAfter(ShiftRightNode, SignControl, ShiftRightNode);
    if (ShiftRightNode->GetUses() == 0) {
      if (RestoredWriteCursor == ShiftRightNode) {
        RestoredWriteCursor = SignControl;
      }
      IREmit->Remove(ShiftRightNode);
    }

    // The saturating shift is now dead only when it has no other consumers.
    // Keep it intact if another operation still uses it.
    if (ShiftLeftNode->GetUses() == 0) {
      if (RestoredWriteCursor == ShiftLeftNode) {
        // Preserve the insertion point before deleting the node it used to
        // name. SetWriteCursorBefore leaves the cursor on its predecessor.
        IREmit->SetWriteCursorBefore(ShiftLeftNode);
        RestoredWriteCursor = IREmit->GetWriteCursor();
      }
      IREmit->Remove(ShiftLeftNode);
    }
    return true;
  }

  bool IsSupportedVectorSize(IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i32Bit:
    case IR::OpSize::i64Bit:
    case IR::OpSize::i128Bit:
    case IR::OpSize::i256Bit: return true;
    default: return false;
    }
  }
} // namespace

void NormalizeWasmVectorExtractsFromSpan(IR::IREmitter* IREmit, const IR::Ref* ExtractNodes, size_t Count) {
  if (IREmit == nullptr || Count == 0) {
    return;
  }
  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  for (size_t I = 0; I < Count; ++I) {
    const IR::Ref Node = ExtractNodes[I];
    const auto* Extract = CurrentIR.GetOp<IR::IROp_VExtractToGPR>(Node);
    const IR::OpSize ElementSize = CurrentIR.GetOp<IR::IROp_Header>(Node)->ElementSize;
    const IR::OrderedNodeWrapper Vector = Extract->Vector;
    const uint8_t Index = Extract->Index;

    if (Vector.IsInvalid()) {
      ERROR_AND_DIE_FMT("Wasm vector extraction received an invalid vector operand");
    }

    IR::OpSize VectorSize;
    IR::Ref VectorNode = nullptr;
    if (Vector.IsImmediate()) {
      const IR::PhysicalRegister Register(Vector);
      if (Register.AsRegClass() != IR::RegClass::FPRFixed) {
        ERROR_AND_DIE_FMT("Wasm vector extraction has an untyped physical FPR source");
      }
      VectorSize = IR::OpSize::i128Bit;
    } else {
      VectorNode = CurrentIR.GetNode(Vector);
      VectorSize = CurrentIR.GetOp<IR::IROp_Header>(Vector)->Size;
    }

    if (!IsSupportedVectorSize(VectorSize) || !IsSupportedLaneSize(ElementSize) ||
        Index >= (IR::OpSizeAsBits(VectorSize) / IR::OpSizeAsBits(ElementSize))) {
      ERROR_AND_DIE_FMT("Wasm vector extraction has invalid sizes/index (source={} element={} index={} immediate={})",
                        IR::OpSizeAsBits(VectorSize), IR::OpSizeAsBits(ElementSize), Index, Vector.IsImmediate());
    }

    IREmit->SetWriteCursorBefore(Node);
    const IR::Ref Replacement = Vector.IsImmediate()
      ? IREmit->_WasmVExtractToGPR(VectorSize, ElementSize, Vector, Index).Node
      : IREmit->_WasmVExtractToGPR(VectorSize, ElementSize, VectorNode, Index).Node;
    IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
    if (Node->GetUses() != 0) {
      ERROR_AND_DIE_FMT("Wasm vector-extract normalization left {} uses of the original op", Node->GetUses());
    }
    if (RestoredWriteCursor == Node) {
      RestoredWriteCursor = Replacement;
    }
    IREmit->Remove(Node);
    CurrentIR = IREmit->ViewIR();
  }

  IREmit->SetWriteCursor(RestoredWriteCursor);
}

void NormalizeWasmVectorSignControlFromSpan(IR::IREmitter* IREmit, const IR::Ref* ShiftRightNodes, size_t Count) {
  if (IREmit == nullptr || Count == 0) {
    return;
  }
  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  for (size_t I = 0; I < Count; ++I) {
    if (NormalizeSignControl(IREmit, CurrentIR, ShiftRightNodes[I], RestoredWriteCursor)) {
      CurrentIR = IREmit->ViewIR();
    }
  }
  IREmit->SetWriteCursor(RestoredWriteCursor);
}

void NormalizeWasmVectors(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  thread_local fextl::vector<IR::Ref> ExtractNodes;
  thread_local fextl::vector<IR::Ref> ShiftRightNodes;
  ExtractNodes.clear();
  ShiftRightNodes.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      if (Op->Op == IR::OP_VEXTRACTTOGPR) {
        ExtractNodes.push_back(CodeNode);
      } else if (Op->Op == IR::OP_VSRSHR) {
        ShiftRightNodes.push_back(CodeNode);
      }
    }
  }

  NormalizeWasmVectorExtractsFromSpan(IREmit, ExtractNodes.data(), ExtractNodes.size());
  NormalizeWasmVectorSignControlFromSpan(IREmit, ShiftRightNodes.data(), ShiftRightNodes.size());
}
} // namespace FEXCore::CPU::Wasm64
