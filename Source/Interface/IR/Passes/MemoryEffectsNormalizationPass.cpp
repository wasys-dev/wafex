// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
struct LoadMemoryOperands {
  IR::RegClass Class;
  IR::OpSize Size;
  IR::OrderedNodeWrapper Addr;
  IR::OrderedNodeWrapper Offset;
  IR::OpSize Align;
  IR::MemOffsetType OffsetType;
  uint8_t OffsetScale;
};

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

LoadMemoryOperands DecodeLoadMemoryOperands(const IR::IRListView& CurrentIR, IR::Ref Node, IR::IROps Op) {
  switch (Op) {
  case IR::OP_LOADMEM: {
    const auto* Load = CurrentIR.GetOp<IR::IROp_LoadMem>(Node);
    return {Load->Class, CurrentIR.GetOp<IR::IROp_Header>(Node)->Size, Load->Addr, Load->Offset, Load->Align, Load->OffsetType,
            Load->OffsetScale};
  }
  case IR::OP_LOADMEMTSO: {
    const auto* Load = CurrentIR.GetOp<IR::IROp_LoadMemTSO>(Node);
    return {Load->Class, CurrentIR.GetOp<IR::IROp_Header>(Node)->Size, Load->Addr, Load->Offset, Load->Align, Load->OffsetType,
            Load->OffsetScale};
  }
  default: ERROR_AND_DIE_FMT("Wasm memory-effects normalization received non-load op {}", IR::GetName(Op));
  }
  __builtin_unreachable();
}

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

void NormalizeWasmMemoryEffectsCollected(IR::IREmitter* IREmit,
                                         std::span<const IR::Ref> LoadNodes,
                                         std::span<const IR::Ref> VectorElementLoadNodes,
                                         std::span<const IR::Ref> VectorBroadcastLoadNodes) {
  if (IREmit == nullptr) {
    return;
  }
  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  for (const IR::Ref Node : LoadNodes) {
    const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
    const IR::IROps Op = Header->Op;
    const bool IsTSO = Op == IR::OP_LOADMEMTSO;
    const LoadMemoryOperands Load = DecodeLoadMemoryOperands(CurrentIR, Node, Op);
    // The generated OrderedNodeWrapper overload stores operands but does not
    // register uses. Snapshot raw refs before construction and use the pointer
    // overload so the replacement is tracked independently of the old load.
    const IR::Ref Addr = CurrentIR.GetNode(Load.Addr);
    const IR::Ref Offset = CurrentIR.GetNode(Load.Offset);

    // Context-indexed memory operations address host CpuState, not guest
    // memory. Leave direct forms for NormalizeWasmContextAccesses; that pass
    // also decodes the dedicated Wasm load forms in case optimization folds
    // an address into FormContextAddress later.
    if (IsDirectHostContextAddress(CurrentIR, Load.Addr)) {
      continue;
    }

    IREmit->SetWriteCursorBefore(Node);
    const IR::Ref Replacement = IsTSO
      ? IREmit->_WasmLoadMemTSO(Load.Class, Load.Size, Addr, Offset, Load.Align, Load.OffsetType, Load.OffsetScale).Node
      : IREmit->_WasmLoadMem(Load.Class, Load.Size, Addr, Offset, Load.Align, Load.OffsetType, Load.OffsetScale).Node;

    IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
    if (Node->GetUses() != 0) {
      ERROR_AND_DIE_FMT("Wasm memory-effects normalization left {} uses of the original load", Node->GetUses());
    }
    if (RestoredWriteCursor == Node) {
      RestoredWriteCursor = Replacement;
    }
    IREmit->Remove(Node);
    CurrentIR = IREmit->ViewIR();
  }

  for (const IR::Ref Node : VectorElementLoadNodes) {
    // Copy all operands before insertion: emitting the replacement can grow
    // the IR arena and invalidate typed pointers into the original node.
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

  for (const IR::Ref Node : VectorBroadcastLoadNodes) {
    // Capture the vector shape and source before emitting: insertion may grow
    // the IR arena and invalidate typed pointers into the original node.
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
  // Z2 W578: Combine 3 TLS vectors into single MeScratch struct.
  struct MeScratch {
    fextl::vector<IR::Ref> LoadNodes;
    fextl::vector<IR::Ref> VectorElementLoadNodes;
    fextl::vector<IR::Ref> VectorBroadcastLoadNodes;
  };
  thread_local MeScratch MeS;
  auto& LoadNodes = MeS.LoadNodes;
  auto& VectorElementLoadNodes = MeS.VectorElementLoadNodes;
  auto& VectorBroadcastLoadNodes = MeS.VectorBroadcastLoadNodes;
  if (!LoadNodes.empty()) LoadNodes.clear();
  if (!VectorElementLoadNodes.empty()) VectorElementLoadNodes.clear();
  if (!VectorBroadcastLoadNodes.empty()) VectorBroadcastLoadNodes.clear();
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
  NormalizeWasmMemoryEffectsCollected(IREmit, LoadNodes, VectorElementLoadNodes, VectorBroadcastLoadNodes);
}
} // namespace FEXCore::CPU::Wasm64
