// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"

#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
namespace {
  [[noreturn]] void RejectContextMemory(IR::IROps Op, const char* Reason) {
    ERROR_AND_DIE_FMT("Wasm context memory normalization rejected {}: {}", IR::GetName(Op), Reason);
  }

  uint32_t GetContextBaseOffset(const IR::IRListView& CurrentIR, IR::OrderedNodeWrapper Offset, IR::IROps MemOp) {
    if (Offset.IsInvalid() || !Offset.IsPointer()) {
      RejectContextMemory(MemOp, "offset is not a constant SSA node");
    }

    const IR::Ref OffsetNode = CurrentIR.GetNode(Offset);
    const auto* OffsetHeader = CurrentIR.GetOp<IR::IROp_Header>(OffsetNode);
    int64_t SignedOffset;
    switch (OffsetHeader->Op) {
    case IR::OP_INLINECONSTANT:
      SignedOffset = CurrentIR.GetOp<IR::IROp_InlineConstant>(OffsetNode)->Constant;
      break;
    case IR::OP_CONSTANT:
      SignedOffset = CurrentIR.GetOp<IR::IROp_Constant>(OffsetNode)->Constant;
      break;
    default:
      RejectContextMemory(MemOp, "offset is not an InlineConstant or Constant");
    }

    if (SignedOffset < 0 || static_cast<uint64_t>(SignedOffset) > std::numeric_limits<uint32_t>::max()) {
      RejectContextMemory(MemOp, "offset does not fit an unsigned 32-bit context base offset");
    }
    return static_cast<uint32_t>(SignedOffset);
  }

  uint32_t GetContextStride(const IR::IRListView& CurrentIR, IR::OrderedNodeWrapper Addr, IR::IROps MemOp) {
    if (Addr.IsInvalid() || !Addr.IsPointer()) {
      RejectContextMemory(MemOp, "address is not a FormContextAddress SSA node");
    }

    const IR::Ref AddrNode = CurrentIR.GetNode(Addr);
    const auto* AddrHeader = CurrentIR.GetOp<IR::IROp_Header>(AddrNode);
    if (AddrHeader->Op != IR::OP_FORMCONTEXTADDRESS) {
      RejectContextMemory(MemOp, "address is not directly produced by FormContextAddress");
    }
    if (AddrHeader->Size != IR::OpSize::i64Bit) {
      RejectContextMemory(MemOp, "FormContextAddress result is not i64");
    }

    const auto* Form = CurrentIR.GetOp<IR::IROp_FormContextAddress>(AddrNode);
    if (Form->Index.IsInvalid() || !Form->Index.IsPointer()) {
      RejectContextMemory(MemOp, "FormContextAddress index is not an SSA value");
    }
    if (CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Form->Index))->Size != IR::OpSize::i8Bit &&
        CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Form->Index))->Size != IR::OpSize::i16Bit &&
        CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Form->Index))->Size != IR::OpSize::i32Bit &&
        CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Form->Index))->Size != IR::OpSize::i64Bit) {
      RejectContextMemory(MemOp, "FormContextAddress index is not an integer GPR width");
    }

    if (Form->Stride == 0 || (Form->Stride & (Form->Stride - 1)) != 0) {
      RejectContextMemory(MemOp, "FormContextAddress stride is not a nonzero power of two");
    }
    return Form->Stride;
  }

  bool IsDirectFormContextAddress(const IR::IRListView& CurrentIR, IR::OrderedNodeWrapper Addr) {
    if (Addr.IsInvalid() || !Addr.IsPointer()) {
      return false;
    }
    return CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Addr))->Op == IR::OP_FORMCONTEXTADDRESS;
  }

  bool IsSupportedContextAccess(IR::RegClass Class, IR::OpSize Size) {
    if (Class == IR::RegClass::GPR) {
      return Size == IR::OpSize::i8Bit || Size == IR::OpSize::i16Bit || Size == IR::OpSize::i32Bit || Size == IR::OpSize::i64Bit;
    }
    if (Class == IR::RegClass::FPR) {
      return Size == IR::OpSize::i8Bit || Size == IR::OpSize::i16Bit || Size == IR::OpSize::i32Bit || Size == IR::OpSize::i64Bit ||
             Size == IR::OpSize::i128Bit;
    }
    return false;
  }

  bool NormalizeContextMemoryAccess(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::Ref Node,
                                    IR::Ref& RestoredWriteCursor) {
    const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
    const IR::IROps MemOp = Header->Op;
    const IR::OpSize Size = Header->Size;
    if (MemOp == IR::OP_WASMVLOADVECTORELEMENT) {
      const auto* Load = CurrentIR.GetOp<IR::IROp_WasmVLoadVectorElement>(Node);
      if (!IsDirectFormContextAddress(CurrentIR, Load->Addr)) {
        return false;
      }

      // Preserve the host CpuState provenance explicitly. Register allocation
      // can replace Addr with a physical GPR before lowering, so the later
      // emitter must not try to infer that provenance from the address value.
      const IR::Ref AddrNode = CurrentIR.GetNode(Load->Addr);
      const auto* Form = CurrentIR.GetOp<IR::IROp_FormContextAddress>(AddrNode);
      const IR::OrderedNodeWrapper Index = Form->Index;
      const uint32_t Stride = GetContextStride(CurrentIR, Load->Addr, MemOp);
      if (IREmit->WalkFindRegClass(Index) != IR::RegClass::GPR) {
        RejectContextMemory(MemOp, "FormContextAddress index is not a GPR");
      }

      const IR::OpSize RegisterSize = Header->Size;
      const IR::OpSize ElementSize = Header->ElementSize;
      const IR::OrderedNodeWrapper DstSrc = Load->DstSrc;
      if (DstSrc.IsInvalid() || !DstSrc.IsPointer()) {
        RejectContextMemory(MemOp, "DstSrc is not an SSA value");
      }
      const uint8_t Lane = Load->Index;
      const IR::Ref DstSrcNode = CurrentIR.GetNode(DstSrc);
      const IR::Ref IndexNode = CurrentIR.GetNode(Index);
      IREmit->SetWriteCursorBefore(Node);
      const IR::Ref Replacement = IREmit->_WasmVLoadContextElement(RegisterSize, ElementSize, DstSrcNode, Lane, IndexNode, Stride).Node;
      IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
      if (Node->GetUses() != 0) {
        RejectContextMemory(MemOp, "context-element replacement left uses of the original load");
      }
      if (RestoredWriteCursor == Node) {
        RestoredWriteCursor = Replacement;
      }
      IREmit->Remove(Node);
      return true;
    }

    const bool IsLoad = MemOp == IR::OP_LOADMEM || MemOp == IR::OP_LOADMEMTSO || MemOp == IR::OP_WASMLOADMEM || MemOp == IR::OP_WASMLOADMEMTSO;
    const bool IsStore = MemOp == IR::OP_STOREMEM;
    if (!IsLoad && !IsStore) {
      return false;
    }

    IR::OrderedNodeWrapper Addr;
    IR::OrderedNodeWrapper Offset;
    IR::OrderedNodeWrapper Value;
    IR::RegClass Class;
    IR::MemOffsetType OffsetType;
    uint8_t OffsetScale;
    if (IsLoad) {
      switch (MemOp) {
      case IR::OP_LOADMEM: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_LoadMem>(Node);
        Addr = Load->Addr;
        Offset = Load->Offset;
        Class = Load->Class;
        OffsetType = Load->OffsetType;
        OffsetScale = Load->OffsetScale;
        break;
      }
      case IR::OP_LOADMEMTSO: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_LoadMemTSO>(Node);
        Addr = Load->Addr;
        Offset = Load->Offset;
        Class = Load->Class;
        OffsetType = Load->OffsetType;
        OffsetScale = Load->OffsetScale;
        break;
      }
      case IR::OP_WASMLOADMEM: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_WasmLoadMem>(Node);
        Addr = Load->Addr;
        Offset = Load->Offset;
        Class = Load->Class;
        OffsetType = Load->OffsetType;
        OffsetScale = Load->OffsetScale;
        break;
      }
      case IR::OP_WASMLOADMEMTSO: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_WasmLoadMemTSO>(Node);
        Addr = Load->Addr;
        Offset = Load->Offset;
        Class = Load->Class;
        OffsetType = Load->OffsetType;
        OffsetScale = Load->OffsetScale;
        break;
      }
      default: __builtin_unreachable();
      }
    } else {
      const auto* Store = CurrentIR.GetOp<IR::IROp_StoreMem>(Node);
      Addr = Store->Addr;
      Offset = Store->Offset;
      Value = Store->Value;
      Class = Store->Class;
      OffsetType = Store->OffsetType;
      OffsetScale = Store->OffsetScale;
    }

    // Ordinary guest-memory operations are outside this pass. Once the address
    // is derived directly from the host CPUState context, malformed or
    // unsupported forms must fail instead of falling through to guest memory.
    if (Addr.IsInvalid() || !Addr.IsPointer()) {
      return false;
    }
    const IR::Ref AddrNode = CurrentIR.GetNode(Addr);
    if (CurrentIR.GetOp<IR::IROp_Header>(AddrNode)->Op != IR::OP_FORMCONTEXTADDRESS) {
      return false;
    }

    const uint32_t BaseOffset = GetContextBaseOffset(CurrentIR, Offset, MemOp);
    const uint32_t Stride = GetContextStride(CurrentIR, Addr, MemOp);
    if (!IsSupportedContextAccess(Class, Size)) {
      RejectContextMemory(MemOp, "register class or access width is unsupported by Wasm context-indexed access");
    }

    if (OffsetType != IR::MemOffsetType::SXTX || OffsetScale != 1) {
      RejectContextMemory(MemOp, "offset must use SXTX with scale 1");
    }

    const auto* Form = CurrentIR.GetOp<IR::IROp_FormContextAddress>(AddrNode);
    const IR::OrderedNodeWrapper FormIndex = Form->Index;
    if (IREmit->WalkFindRegClass(FormIndex) != IR::RegClass::GPR) {
      RejectContextMemory(MemOp, "FormContextAddress index is not a GPR");
    }
    if (!IsLoad && (Value.IsInvalid() || !Value.IsPointer())) {
      RejectContextMemory(MemOp, "store value is not an SSA value");
    }
    if (!IsLoad && IREmit->WalkFindRegClass(Value) != Class) {
      RejectContextMemory(MemOp, "store value register class does not match the memory operation");
    }

    // A Wasm guest-load form may have been retained for fault semantics until
    // this pass, then proven to address host CpuState. If its value is dead,
    // dropping this nonfaulting host-state read is safe and avoids handing an
    // unused pure LoadContext result to register allocation.
    if (IsLoad && Node->GetUses() == 0) {
      IREmit->SetWriteCursorBefore(Node);
      if (RestoredWriteCursor == Node) {
        RestoredWriteCursor = IREmit->GetWriteCursor();
      }
      IREmit->Remove(Node);
      return true;
    }

    IREmit->SetWriteCursorBefore(Node);
    IR::Ref Replacement;
    const IR::Ref Index = CurrentIR.GetNode(FormIndex);
    if (IsLoad) {
      Replacement = Class == IR::RegClass::GPR
                      ? IREmit->_LoadContextGPRIndexed(Index, Size, BaseOffset, Stride).Node
                      : IREmit->_LoadContextFPRIndexed(Index, Size, BaseOffset, Stride).Node;
      IREmit->ReplaceUsesWithAfter(Node, Replacement, Node);
    } else {
      const IR::Ref StoreValue = CurrentIR.GetNode(Value);
      Replacement = Class == IR::RegClass::GPR
                      ? IREmit->_StoreContextGPRIndexed(StoreValue, Index, Size, BaseOffset, Stride).Node
                      : IREmit->_StoreContextFPRIndexed(StoreValue, Index, Size, BaseOffset, Stride).Node;
    }

    if (Node->GetUses() != 0) {
      RejectContextMemory(MemOp, "replacement left uses of the original memory node");
    }
    if (RestoredWriteCursor == Node) {
      RestoredWriteCursor = Replacement;
    }
    IREmit->Remove(Node);
    return true;
  }
} // namespace

void NormalizeWasmContextAccesses(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  thread_local fextl::vector<IR::Ref> MemoryNodes;
  MemoryNodes.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      if (Op->Op == IR::OP_LOADMEM || Op->Op == IR::OP_LOADMEMTSO || Op->Op == IR::OP_WASMLOADMEM ||
          Op->Op == IR::OP_WASMLOADMEMTSO || Op->Op == IR::OP_WASMVLOADVECTORELEMENT || Op->Op == IR::OP_STOREMEM) {
        MemoryNodes.push_back(CodeNode);
      }
    }
  }

  IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  for (const IR::Ref Node : MemoryNodes) {
    if (NormalizeContextMemoryAccess(IREmit, CurrentIR, Node, RestoredWriteCursor)) {
      CurrentIR = IREmit->ViewIR();
    }
  }
  IREmit->SetWriteCursor(RestoredWriteCursor);
}
} // namespace FEXCore::CPU::Wasm64
