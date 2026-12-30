// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"
#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
namespace {
struct VectorElementLoadOperands {
  IR::OpSize RegisterSize;
  IR::OpSize ElementSize;
  IR::OrderedNodeWrapper DstSrc;
  uint8_t Index;
  IR::OrderedNodeWrapper Addr;
};

struct VectorBroadcastLoadOperands {
  IR::OpSize RegisterSize;
  IR::OpSize ElementSize;
  IR::OrderedNodeWrapper Address;
};

VectorElementLoadOperands DecodeVectorElementLoadOperands(const IR::IRListView& CurrentIR, IR::Ref Node) {
  const auto* Load = CurrentIR.GetOp<IR::IROp_VLoadVectorElement>(Node);
  const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
  return {Header->Size, Header->ElementSize, Load->DstSrc, Load->Index, Load->Addr};
}

VectorBroadcastLoadOperands DecodeVectorBroadcastLoadOperands(const IR::IRListView& CurrentIR, IR::Ref Node) {
  const auto* Load = CurrentIR.GetOp<IR::IROp_VBroadcastFromMem>(Node);
  const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
  return {Header->Size, Header->ElementSize, Load->Address};
}

bool IsDirectHostContextAddress(const IR::IRListView& CurrentIR, IR::OrderedNodeWrapper Addr) {
  if (Addr.IsInvalid() || !Addr.IsPointer()) {
    return false;
  }
  return CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Addr))->Op == IR::OP_FORMCONTEXTADDRESS;
}

} // namespace

void NormalizeWasmMemoryEffectsFromSpans(IR::IREmitter* IREmit,
                                         const IR::Ref* LoadNodes, size_t LoadCount,
                                         const IR::Ref* VectorElementLoadNodes, size_t VectorElementLoadCount,
                                         const IR::Ref* VectorBroadcastLoadNodes, size_t VectorBroadcastLoadCount) {
  if (IREmit == nullptr || (LoadCount == 0 && VectorElementLoadCount == 0 && VectorBroadcastLoadCount == 0)) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  static_assert(sizeof(IR::IROp_LoadMem) == sizeof(IR::IROp_WasmLoadMem));
  static_assert(offsetof(IR::IROp_LoadMem, Class) == offsetof(IR::IROp_WasmLoadMem, Class));
  static_assert(offsetof(IR::IROp_LoadMem, Addr) == offsetof(IR::IROp_WasmLoadMem, Addr));
  static_assert(offsetof(IR::IROp_LoadMem, Offset) == offsetof(IR::IROp_WasmLoadMem, Offset));
  static_assert(offsetof(IR::IROp_LoadMem, Align) == offsetof(IR::IROp_WasmLoadMem, Align));
  static_assert(offsetof(IR::IROp_LoadMem, OffsetType) == offsetof(IR::IROp_WasmLoadMem, OffsetType));
  static_assert(offsetof(IR::IROp_LoadMem, OffsetScale) == offsetof(IR::IROp_WasmLoadMem, OffsetScale));
  static_assert(sizeof(IR::IROp_LoadMemTSO) == sizeof(IR::IROp_WasmLoadMemTSO));
  static_assert(offsetof(IR::IROp_LoadMemTSO, Class) == offsetof(IR::IROp_WasmLoadMemTSO, Class));
  static_assert(offsetof(IR::IROp_LoadMemTSO, Addr) == offsetof(IR::IROp_WasmLoadMemTSO, Addr));
  static_assert(offsetof(IR::IROp_LoadMemTSO, Offset) == offsetof(IR::IROp_WasmLoadMemTSO, Offset));
  static_assert(offsetof(IR::IROp_LoadMemTSO, Align) == offsetof(IR::IROp_WasmLoadMemTSO, Align));
  static_assert(offsetof(IR::IROp_LoadMemTSO, OffsetType) == offsetof(IR::IROp_WasmLoadMemTSO, OffsetType));
  static_assert(offsetof(IR::IROp_LoadMemTSO, OffsetScale) == offsetof(IR::IROp_WasmLoadMemTSO, OffsetScale));

  for (size_t I = 0; I < LoadCount; ++I) {
    const IR::Ref Node = LoadNodes[I];
    auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
    const IR::IROps Op = Header->Op;
    const bool IsTSO = Op == IR::OP_LOADMEMTSO;
    const IR::OrderedNodeWrapper Addr = IsTSO
      ? CurrentIR.GetOp<IR::IROp_LoadMemTSO>(Node)->Addr
      : CurrentIR.GetOp<IR::IROp_LoadMem>(Node)->Addr;

    if (IsDirectHostContextAddress(CurrentIR, Addr)) {
      continue;
    }

    // Identical IR schema (proven by static_assert above): upgrade opcode in place
    // with 0 node allocations, 0 ReplaceUsesWithAfter scans, and 0 ViewIR refreshes.
    Header->Op = IsTSO ? IR::OP_WASMLOADMEMTSO : IR::OP_WASMLOADMEM;
  }

  for (size_t I = 0; I < VectorElementLoadCount; ++I) {
    const IR::Ref Node = VectorElementLoadNodes[I];
    const VectorElementLoadOperands Load = DecodeVectorElementLoadOperands(CurrentIR, Node);
    const IR::Ref DstSrc = CurrentIR.GetNode(Load.DstSrc);
    const IR::Ref Addr = CurrentIR.GetNode(Load.Addr);
    IREmit->SetWriteCursorBefore(Node);
    const IR::Ref Replacement = IREmit->_WasmVLoadVectorElement(Load.RegisterSize, Load.ElementSize, DstSrc, Load.Index, Addr).Node;
    IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
    if (Node->GetUses() != 0) {
      ERROR_AND_DIE_FMT("Wasm vector-element load normalization left {} uses of the original load", Node->GetUses());
    }
    if (RestoredWriteCursor == Node) {
      RestoredWriteCursor = Replacement;
    }
    IREmit->Remove(Node);
    CurrentIR = IREmit->ViewIR();
  }

  for (size_t I = 0; I < VectorBroadcastLoadCount; ++I) {
    const IR::Ref Node = VectorBroadcastLoadNodes[I];
    const VectorBroadcastLoadOperands Load = DecodeVectorBroadcastLoadOperands(CurrentIR, Node);
    const IR::Ref Address = CurrentIR.GetNode(Load.Address);
    IREmit->SetWriteCursorBefore(Node);
    const IR::Ref Replacement = IREmit->_WasmVBroadcastFromMem(Load.RegisterSize, Load.ElementSize, Address).Node;
    IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
    if (Node->GetUses() != 0) {
      ERROR_AND_DIE_FMT("Wasm vector-broadcast load normalization left {} uses of the original load", Node->GetUses());
    }
    if (RestoredWriteCursor == Node) {
      RestoredWriteCursor = Replacement;
    }
    IREmit->Remove(Node);
    CurrentIR = IREmit->ViewIR();
  }

  IREmit->SetWriteCursor(RestoredWriteCursor);
}

void NormalizeWasmMemoryEffects(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  // Keep a stable work list because this pass inserts a side-effecting
  // replacement and removes the original pure load.
  thread_local fextl::vector<IR::Ref> LoadNodes;
  LoadNodes.clear();
  thread_local fextl::vector<IR::Ref> VectorElementLoadNodes;
  VectorElementLoadNodes.clear();
  thread_local fextl::vector<IR::Ref> VectorBroadcastLoadNodes;
  VectorBroadcastLoadNodes.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      if (Op->Op == IR::OP_LOADMEM || Op->Op == IR::OP_LOADMEMTSO) {
        LoadNodes.push_back(CodeNode);
      } else if (Op->Op == IR::OP_VLOADVECTORELEMENT) {
        VectorElementLoadNodes.push_back(CodeNode);
      } else if (Op->Op == IR::OP_VBROADCASTFROMMEM) {
        VectorBroadcastLoadNodes.push_back(CodeNode);
      }
    }
  }

  NormalizeWasmMemoryEffectsFromSpans(IREmit,
                                      LoadNodes.data(), LoadNodes.size(),
                                      VectorElementLoadNodes.data(), VectorElementLoadNodes.size(),
                                      VectorBroadcastLoadNodes.data(), VectorBroadcastLoadNodes.size());
}
} // namespace FEXCore::CPU::Wasm64
