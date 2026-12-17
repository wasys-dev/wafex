// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FEXCore::CPU::Wasm64 {
namespace {
bool TryGetConstValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Wrapper, uint64_t& Out) {
  if (Wrapper.IsInvalid() || !Wrapper.IsPointer()) {
    return false;
  }
  const IR::Ref Node = IR.GetNode(Wrapper);
  const auto* H = IR.GetOp<IR::IROp_Header>(Node);
  if (H->Op == IR::OP_CONSTANT) {
    Out = IR.GetOp<IR::IROp_Constant>(Node)->Constant;
    return true;
  }
  if (H->Op == IR::OP_INLINECONSTANT) {
    Out = IR.GetOp<IR::IROp_InlineConstant>(Node)->Constant;
    return true;
  }
  return false;
}

uint32_t SizeBytes(IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: return 1;
  case IR::OpSize::i16Bit: return 2;
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  case IR::OpSize::i128Bit: return 16;
  default: return 8;
  }
}
} // namespace

void NormalizeWasmAlgebraic(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  std::vector<IR::Ref> Nodes;
  std::vector<IR::Ref> ToRemove;

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      Nodes.push_back(Node);
    }

    for (IR::Ref Node : Nodes) {
      CurrentIR = IREmit->ViewIR();
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      if (Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit) {
        continue;
      }

      auto TryIdentity = [&](IR::OrderedNodeWrapper Src1, IR::OrderedNodeWrapper Src2, bool AllowCommutativeZero) {
        if (Src1.IsInvalid() || !Src1.IsPointer() || Src2.IsInvalid() || !Src2.IsPointer()) {
          return false;
        }
        uint64_t C2 = 0;
        if (TryGetConstValue(CurrentIR, Src2, C2) && C2 == 0) {
          IR::Ref S1 = CurrentIR.GetNode(Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S1, Node);
            ToRemove.push_back(Node);
            return true;
          }
        }
        if (AllowCommutativeZero) {
          uint64_t C1 = 0;
          if (TryGetConstValue(CurrentIR, Src1, C1) && C1 == 0) {
            IR::Ref S2 = CurrentIR.GetNode(Src2);
            if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
              IREmit->ReplaceUsesWithAfter(Node, S2, Node);
              ToRemove.push_back(Node);
              return true;
            }
          }
        }
        return false;
      };

      switch (Header->Op) {
      case IR::OP_ADD: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Add>(Node);
        TryIdentity(Op->Src1, Op->Src2, true);
        break;
      }
      case IR::OP_SUB: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Sub>(Node);
        if (!TryIdentity(Op->Src1, Op->Src2, false)) {
          if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
              CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
            IREmit->SetWriteCursorBefore(Node);
            auto Z = IREmit->_Constant(0);
            Z.first->Header.Size = Header->Size;
            IREmit->ReplaceUsesWithAfter(Node, Z.Node, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_OR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Or>(Node);
        TryIdentity(Op->Src1, Op->Src2, true);
        break;
      }
      case IR::OP_XOR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Xor>(Node);
        if (!TryIdentity(Op->Src1, Op->Src2, true)) {
          if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
              CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
            IREmit->SetWriteCursorBefore(Node);
            auto Z = IREmit->_Constant(0);
            Z.first->Header.Size = Header->Size;
            IREmit->ReplaceUsesWithAfter(Node, Z.Node, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_AND: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_And>(Node);
        uint64_t C1 = 0, C2 = 0;
        if ((TryGetConstValue(CurrentIR, Op->Src2, C2) && C2 == 0) ||
            (TryGetConstValue(CurrentIR, Op->Src1, C1) && C1 == 0)) {
          IREmit->SetWriteCursorBefore(Node);
          auto Z = IREmit->_Constant(0);
          Z.first->Header.Size = Header->Size;
          IREmit->ReplaceUsesWithAfter(Node, Z.Node, Node);
          ToRemove.push_back(Node);
        }
        break;
      }
      case IR::OP_LSHL: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshl>(Node);
        TryIdentity(Op->Src1, Op->Src2, false);
        break;
      }
      case IR::OP_LSHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshr>(Node);
        TryIdentity(Op->Src1, Op->Src2, false);
        break;
      }
      case IR::OP_ASHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Ashr>(Node);
        TryIdentity(Op->Src1, Op->Src2, false);
        break;
      }
      default:
        break;
      }
    }
  }

  for (IR::Ref Node : ToRemove) {
    IREmit->Remove(Node);
  }
}

void NormalizeWasmLocalContextForwarding(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  struct CachedSlot {
    IR::OpSize Size;
    IR::Ref Value;
  };
  std::unordered_map<uint32_t, CachedSlot> ActiveStores;
  std::vector<IR::Ref> Nodes;
  std::vector<IR::Ref> ToRemove;

  auto InvalidateRange = [&](uint32_t Start, uint32_t Bytes) {
    const uint32_t End = Start + Bytes;
    for (auto It = ActiveStores.begin(); It != ActiveStores.end();) {
      const uint32_t SlotStart = It->first;
      const uint32_t SlotEnd = SlotStart + SizeBytes(It->second.Size);
      if (Start < SlotEnd && End > SlotStart) {
        It = ActiveStores.erase(It);
      } else {
        ++It;
      }
    }
  };

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    ActiveStores.clear();
    Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      Nodes.push_back(Node);
    }

    for (IR::Ref Node : Nodes) {
      CurrentIR = IREmit->ViewIR();
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      switch (Header->Op) {
      case IR::OP_STORECONTEXT: {
        const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
        const uint32_t Bytes = SizeBytes(Header->Size);
        InvalidateRange(Store->Offset, Bytes);
        if (Store->Class == IR::RegClass::GPR && Store->Value.IsPointer() &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          IR::Ref ValNode = CurrentIR.GetNode(Store->Value);
          if (CurrentIR.GetOp<IR::IROp_Header>(ValNode)->Size == Header->Size) {
            ActiveStores[Store->Offset] = {Header->Size, ValNode};
          }
        }
        break;
      }
      case IR::OP_LOADCONTEXT: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_LoadContext>(Node);
        if (Load->Class == IR::RegClass::GPR) {
          auto It = ActiveStores.find(Load->Offset);
          if (It != ActiveStores.end() && It->second.Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, It->second.Value, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_SYSCALL:
      case IR::OP_WASMSYSCALL:
      case IR::OP_THUNK:
      case IR::OP_STORECONTEXTINDEXED:
      case IR::OP_STORECONTEXTPAIR:
      case IR::OP_EXITFUNCTION:
      case IR::OP_CALLBACKRETURN:
      case IR::OP_JUMP:
      case IR::OP_CONDJUMP:
      case IR::OP_BREAK:
        ActiveStores.clear();
        break;
      default:
        break;
      }
    }
  }

  for (IR::Ref Node : ToRemove) {
    IREmit->Remove(Node);
  }
}
} // namespace FEXCore::CPU::Wasm64
