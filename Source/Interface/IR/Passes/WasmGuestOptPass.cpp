// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"

#include <array>
#include <cstdint>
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

bool IsKnownZeroExt32(const IR::IRListView& IR, IR::Ref Node) {
  const auto* H = IR.GetOp<IR::IROp_Header>(Node);
  switch (H->Op) {
  case IR::OP_CONSTANT:
    return (IR.GetOp<IR::IROp_Constant>(Node)->Constant >> 32) == 0;
  case IR::OP_INLINECONSTANT:
    return (IR.GetOp<IR::IROp_InlineConstant>(Node)->Constant >> 32) == 0;
  case IR::OP_BFE: {
    const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
    return Bfe->Width <= 32 && Bfe->lsb == 0;
  }
  case IR::OP_LOADMEM:
  case IR::OP_LOADMEMTSO:
  case IR::OP_WASMLOADMEM:
  case IR::OP_WASMLOADMEMTSO:
    return H->Size <= IR::OpSize::i32Bit;
  case IR::OP_AND: {
    if (H->Size == IR::OpSize::i32Bit) return true;
    const auto* Op = IR.GetOp<IR::IROp_And>(Node);
    uint64_t C = 0;
    return (TryGetConstValue(IR, Op->Src1, C) && (C >> 32) == 0) ||
           (TryGetConstValue(IR, Op->Src2, C) && (C >> 32) == 0);
  }
  case IR::OP_LSHR: {
    if (H->Size == IR::OpSize::i32Bit) return true;
    const auto* Op = IR.GetOp<IR::IROp_Lshr>(Node);
    uint64_t Sh = 0;
    return TryGetConstValue(IR, Op->Src2, Sh) && Sh >= 32;
  }
  case IR::OP_ADD:
  case IR::OP_SUB:
  case IR::OP_MUL:
  case IR::OP_UMUL:
  case IR::OP_UDIV:
  case IR::OP_OR:
  case IR::OP_XOR:
  case IR::OP_LSHL:
  case IR::OP_ASHR:
  case IR::OP_ROR:
  case IR::OP_NEG:
  case IR::OP_NOT:
  case IR::OP_ANDN:
  case IR::OP_ADDSHIFT:
  case IR::OP_SUBSHIFT:
  case IR::OP_ORLSHL:
  case IR::OP_ORLSHR:
  case IR::OP_ORNROR:
  case IR::OP_ADDWITHFLAGS:
  case IR::OP_SUBWITHFLAGS:
  case IR::OP_ADC:
  case IR::OP_SBB:
  case IR::OP_ADCWITHFLAGS:
  case IR::OP_SBBWITHFLAGS:
  case IR::OP_SELECT:
  case IR::OP_NZCVSELECT:
  case IR::OP_NZCVSELECTINCREMENT:
  case IR::OP_FINDLSB:
  case IR::OP_FINDMSB:
  case IR::OP_POPCOUNT:
  case IR::OP_COUNTLEADINGZEROES:
  case IR::OP_FINDTRAILINGZEROES:
  case IR::OP_FLOAT_TOGPR_ZS:
  case IR::OP_FLOAT_TOGPR_S:
    return H->Size == IR::OpSize::i32Bit;
  default:
    return false;
  }
}
} // namespace

void NormalizeWasmAlgebraic(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  std::vector<IR::Ref> Nodes;
  Nodes.reserve(64);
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

      auto EmitFoldedConst = [&](uint64_t Value) {
        if (Header->Size == IR::OpSize::i32Bit) {
          Value &= 0xFFFFFFFFULL;
        }
        IREmit->SetWriteCursorBefore(Node);
        auto C = IREmit->_Constant(Value);
        C.first->Header.Size = Header->Size;
        IREmit->ReplaceUsesWithAfter(Node, C.Node, Node);
        ToRemove.push_back(Node);
      };

      switch (Header->Op) {
      case IR::OP_ADD: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Add>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 + C2);
        } else {
          TryIdentity(Op->Src1, Op->Src2, true);
        }
        break;
      }
      case IR::OP_SUB: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Sub>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 - C2);
        } else if (!TryIdentity(Op->Src1, Op->Src2, false)) {
          if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
              CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
            EmitFoldedConst(0);
          }
        }
        break;
      }
      case IR::OP_OR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Or>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 | C2);
        } else if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
                   CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S1, Node);
            ToRemove.push_back(Node);
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, true);
        }
        break;
      }
      case IR::OP_XOR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Xor>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 ^ C2);
        } else if (!TryIdentity(Op->Src1, Op->Src2, true)) {
          if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
              CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
            EmitFoldedConst(0);
          }
        }
        break;
      }
      case IR::OP_AND: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_And>(Node);
        uint64_t C1 = 0, C2 = 0;
        const uint64_t AllOnes = (Header->Size == IR::OpSize::i32Bit) ? 0xFFFFFFFFULL : ~0ULL;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 & C2);
        } else if ((TryGetConstValue(CurrentIR, Op->Src2, C2) && C2 == 0) ||
            (TryGetConstValue(CurrentIR, Op->Src1, C1) && C1 == 0)) {
          EmitFoldedConst(0);
        } else if (TryGetConstValue(CurrentIR, Op->Src2, C2) && (C2 & AllOnes) == AllOnes && Op->Src1.IsPointer()) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S1, Node);
            ToRemove.push_back(Node);
          }
        } else if (TryGetConstValue(CurrentIR, Op->Src1, C1) && (C1 & AllOnes) == AllOnes && Op->Src2.IsPointer()) {
          IR::Ref S2 = CurrentIR.GetNode(Op->Src2);
          if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S2, Node);
            ToRemove.push_back(Node);
          }
        } else if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
                   CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S1, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_MUL: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Mul>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          EmitFoldedConst(C1 * C2);
        } else if ((TryGetConstValue(CurrentIR, Op->Src2, C2) && C2 == 0) ||
            (TryGetConstValue(CurrentIR, Op->Src1, C1) && C1 == 0)) {
          EmitFoldedConst(0);
        } else if (TryGetConstValue(CurrentIR, Op->Src2, C2) && C2 == 1 && Op->Src1.IsPointer()) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S1, Node);
            ToRemove.push_back(Node);
          }
        } else if (TryGetConstValue(CurrentIR, Op->Src1, C1) && C1 == 1 && Op->Src2.IsPointer()) {
          IR::Ref S2 = CurrentIR.GetNode(Op->Src2);
          if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, S2, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_LSHL: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshl>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(C1) << (C2 & 31));
          } else {
            EmitFoldedConst(C1 << (C2 & 63));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, false);
        }
        break;
      }
      case IR::OP_LSHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshr>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(C1) >> (C2 & 31));
          } else {
            EmitFoldedConst(C1 >> (C2 & 63));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, false);
        }
        break;
      }
      case IR::OP_ASHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Ashr>(Node);
        uint64_t C1 = 0, C2 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src1, C1) && TryGetConstValue(CurrentIR, Op->Src2, C2)) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(static_cast<int32_t>(C1) >> (C2 & 31)));
          } else {
            EmitFoldedConst(static_cast<uint64_t>(static_cast<int64_t>(C1) >> (C2 & 63)));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, false);
        }
        break;
      }
      case IR::OP_BFE: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Bfe>(Node);
        uint64_t C1 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src, C1)) {
          const uint64_t Mask = Op->Width >= 64 ? ~0ULL : ((1ULL << Op->Width) - 1ULL);
          const uint64_t Val = (Op->Width == 0 || Op->lsb >= 64) ? 0ULL : ((C1 >> Op->lsb) & Mask);
          EmitFoldedConst(Val);
        } else if (Op->lsb == 0 && Op->Src.IsPointer()) {
          IR::Ref SrcNode = CurrentIR.GetNode(Op->Src);
          const auto* SrcH = CurrentIR.GetOp<IR::IROp_Header>(SrcNode);
          if (Op->Width == 32 && IsKnownZeroExt32(CurrentIR, SrcNode)) {
            IREmit->ReplaceUsesWithAfter(Node, SrcNode, Node);
            ToRemove.push_back(Node);
          } else if (SrcH->Op == IR::OP_BFE && CurrentIR.GetOp<IR::IROp_Bfe>(SrcNode)->lsb == 0 &&
                     CurrentIR.GetOp<IR::IROp_Bfe>(SrcNode)->Width <= Op->Width &&
                     SrcH->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, SrcNode, Node);
            ToRemove.push_back(Node);
          } else if ((SrcH->Op == IR::OP_LOADMEM || SrcH->Op == IR::OP_LOADMEMTSO ||
                      SrcH->Op == IR::OP_WASMLOADMEM || SrcH->Op == IR::OP_WASMLOADMEMTSO) &&
                     SizeBytes(SrcH->Size) * 8 <= Op->Width) {
            IREmit->ReplaceUsesWithAfter(Node, SrcNode, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_SELECT: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Select>(Node);
        if (Op->Cond == IR::CondClass::AL && Op->TrueVal.IsPointer()) {
          IR::Ref T = CurrentIR.GetNode(Op->TrueVal);
          if (CurrentIR.GetOp<IR::IROp_Header>(T)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, T, Node);
            ToRemove.push_back(Node);
          }
        } else if (Op->TrueVal.IsPointer() && Op->FalseVal.IsPointer() &&
                   CurrentIR.GetNode(Op->TrueVal) == CurrentIR.GetNode(Op->FalseVal)) {
          IR::Ref T = CurrentIR.GetNode(Op->TrueVal);
          if (CurrentIR.GetOp<IR::IROp_Header>(T)->Size == Header->Size) {
            IREmit->ReplaceUsesWithAfter(Node, T, Node);
            ToRemove.push_back(Node);
          }
        }
        break;
      }
      case IR::OP_SBFE: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Sbfe>(Node);
        uint64_t C1 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src, C1) && Op->Width > 0 && Op->Width <= 64 && Op->lsb < 64) {
          const uint64_t Shifted = C1 >> Op->lsb;
          const uint64_t Val = Op->Width == 64
            ? Shifted
            : static_cast<uint64_t>(static_cast<int64_t>(Shifted << (64 - Op->Width)) >> (64 - Op->Width));
          EmitFoldedConst(Val);
        } else if (Op->lsb == 0 && Op->Src.IsPointer()) {
          IR::Ref SrcNode = CurrentIR.GetNode(Op->Src);
          const auto* SrcH = CurrentIR.GetOp<IR::IROp_Header>(SrcNode);
          if (SrcH->Op == IR::OP_SBFE && SrcH->Size == Header->Size) {
            const auto* Inner = CurrentIR.GetOp<IR::IROp_Sbfe>(SrcNode);
            if (Inner->lsb == 0 && Inner->Width <= Op->Width) {
              IREmit->ReplaceUsesWithAfter(Node, SrcNode, Node);
              ToRemove.push_back(Node);
            }
          }
        }
        break;
      }
      case IR::OP_NEG: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Neg>(Node);
        uint64_t C1 = 0;
        if (Op->Cond == IR::CondClass::AL && TryGetConstValue(CurrentIR, Op->Src, C1)) {
          EmitFoldedConst(0ULL - C1);
        }
        break;
      }
      case IR::OP_NOT: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Not>(Node);
        uint64_t C1 = 0;
        if (TryGetConstValue(CurrentIR, Op->Src, C1)) {
          EmitFoldedConst(~C1);
        }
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
  ToRemove.clear();

  // Strip redundant OP_BFE(32, 0, Src) from 32-bit operand consumers.
  CurrentIR = IREmit->ViewIR();
  std::vector<IR::Ref> CandidateBFEs;
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      Nodes.push_back(Node);
    }
    for (IR::Ref Node : Nodes) {
      CurrentIR = IREmit->ViewIR();
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      uint8_t CheckArgs = 0;
      switch (Header->Op) {
      case IR::OP_ADD:
      case IR::OP_SUB:
      case IR::OP_MUL:
      case IR::OP_AND:
      case IR::OP_OR:
      case IR::OP_XOR:
      case IR::OP_LSHL:
      case IR::OP_LSHR:
      case IR::OP_ASHR:
      case IR::OP_ROR:
      case IR::OP_ANDN:
      case IR::OP_ADDSHIFT:
      case IR::OP_SUBSHIFT:
      case IR::OP_ORLSHL:
      case IR::OP_ORLSHR:
      case IR::OP_ORNROR:
      case IR::OP_ADDWITHFLAGS:
      case IR::OP_SUBWITHFLAGS:
      case IR::OP_ADDNZCV:
      case IR::OP_SUBNZCV:
        if (Header->Size == IR::OpSize::i32Bit) CheckArgs = 2;
        break;
      case IR::OP_CONDJUMP: {
        const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
        if (!CJ->FromNZCV && CJ->CompareSize == IR::OpSize::i32Bit) CheckArgs = 2;
        break;
      }
      case IR::OP_SELECT: {
        const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(Node);
        if (Sel->Cond != IR::CondClass::AL && Sel->CompareSize == IR::OpSize::i32Bit) CheckArgs = 2;
        break;
      }
      case IR::OP_STOREMEM:
      case IR::OP_STOREMEMTSO:
        if (Header->Size <= IR::OpSize::i32Bit) CheckArgs = 1;
        break;
      default:
        break;
      }
      for (uint8_t ArgIdx = 0; ArgIdx < CheckArgs; ++ArgIdx) {
        const auto Arg = Header->Args[ArgIdx];
        if (Arg.IsInvalid() || !Arg.IsPointer()) continue;
        IR::Ref ArgNode = CurrentIR.GetNode(Arg);
        const auto* ArgHeader = CurrentIR.GetOp<IR::IROp_Header>(ArgNode);
        if (ArgHeader->Op == IR::OP_BFE) {
          const auto* Bfe = CurrentIR.GetOp<IR::IROp_Bfe>(ArgNode);
          if (Bfe->Width == 32 && Bfe->lsb == 0 && Bfe->Src.IsPointer()) {
            IREmit->ReplaceNodeArgument(Node, ArgIdx, CurrentIR.GetNode(Bfe->Src));
            CandidateBFEs.push_back(ArgNode);
          }
        }
      }
    }
  }

  std::sort(CandidateBFEs.begin(), CandidateBFEs.end());
  CandidateBFEs.erase(std::unique(CandidateBFEs.begin(), CandidateBFEs.end()), CandidateBFEs.end());
  for (IR::Ref BfeNode : CandidateBFEs) {
    if (BfeNode->GetUses() == 0) {
      IREmit->Remove(BfeNode);
    }
  }
}

void NormalizeWasmLocalContextForwarding(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  struct CachedSlot {
    uint32_t Offset;
    uint32_t Bytes;
    IR::OpSize Size;
    IR::RegClass Class;
    IR::Ref Value;
    IR::Ref LastStoreNode {nullptr};
  };
  std::array<CachedSlot, 64> ActiveStores {};
  size_t ActiveCount = 0;
  std::vector<IR::Ref> Nodes;
  Nodes.reserve(64);
  std::vector<IR::Ref> ToRemove;

  auto InvalidateRange = [&](uint32_t Start, uint32_t Bytes) {
    const uint32_t End = Start + Bytes;
    size_t Out = 0;
    for (size_t I = 0; I < ActiveCount; ++I) {
      const uint32_t SlotStart = ActiveStores[I].Offset;
      const uint32_t SlotEnd = SlotStart + ActiveStores[I].Bytes;
      if (Start < SlotEnd && End > SlotStart) {
        continue;
      }
      ActiveStores[Out++] = ActiveStores[I];
    }
    ActiveCount = Out;
  };

  auto ClearPendingStores = [&]() {
    for (size_t I = 0; I < ActiveCount; ++I) {
      ActiveStores[I].LastStoreNode = nullptr;
    }
  };

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    ActiveCount = 0;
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
        for (size_t I = 0; I < ActiveCount; ++I) {
          const auto& Slot = ActiveStores[I];
          if (Slot.LastStoreNode != nullptr && Slot.Offset == Store->Offset &&
              Slot.Class == Store->Class && Slot.Bytes <= Bytes) {
            ToRemove.push_back(Slot.LastStoreNode);
          }
        }
        InvalidateRange(Store->Offset, Bytes);
        const bool IsSupportedGPR =
          Store->Class == IR::RegClass::GPR &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit);
        const bool IsSupportedFPR =
          Store->Class == IR::RegClass::FPR &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit);
        if ((IsSupportedGPR || IsSupportedFPR) && Store->Value.IsPointer() && ActiveCount < ActiveStores.size()) {
          IR::Ref ValNode = CurrentIR.GetNode(Store->Value);
          if (CurrentIR.GetOp<IR::IROp_Header>(ValNode)->Size == Header->Size) {
            ActiveStores[ActiveCount++] = {Store->Offset, Bytes, Header->Size, Store->Class, ValNode, Node};
          }
        }
        break;
      }
      case IR::OP_LOADCONTEXT: {
        const auto* Load = CurrentIR.GetOp<IR::IROp_LoadContext>(Node);
        if ((Load->Class == IR::RegClass::GPR && (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) ||
            (Load->Class == IR::RegClass::FPR &&
             (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit))) {
          bool Forwarded = false;
          for (size_t I = 0; I < ActiveCount; ++I) {
            const auto& Slot = ActiveStores[I];
            if (Slot.Offset == Load->Offset && Slot.Class == Load->Class && Slot.Size == Header->Size) {
              IREmit->ReplaceUsesWithAfter(Node, Slot.Value, Node);
              ToRemove.push_back(Node);
              Forwarded = true;
              break;
            }
          }
          if (!Forwarded) {
            const uint32_t Bytes = SizeBytes(Header->Size);
            const uint32_t End = Load->Offset + Bytes;
            for (size_t I = 0; I < ActiveCount; ++I) {
              const uint32_t SlotStart = ActiveStores[I].Offset;
              const uint32_t SlotEnd = SlotStart + ActiveStores[I].Bytes;
              if (Load->Offset < SlotEnd && End > SlotStart) {
                ActiveStores[I].LastStoreNode = nullptr;
              }
            }
            if (ActiveCount < ActiveStores.size()) {
              InvalidateRange(Load->Offset, Bytes);
              ActiveStores[ActiveCount++] = {Load->Offset, Bytes, Header->Size, Load->Class, Node, nullptr};
            }
          }
        } else {
          ClearPendingStores();
        }
        break;
      }
      case IR::OP_LOADMEM:
      case IR::OP_LOADMEMPAIR:
      case IR::OP_LOADMEMTSO:
      case IR::OP_STOREMEM:
      case IR::OP_STOREMEMPAIR:
      case IR::OP_STOREMEMTSO:
      case IR::OP_WASMLOADMEM:
      case IR::OP_WASMLOADMEMTSO:
      case IR::OP_CAS:
      case IR::OP_CASPAIR:
      case IR::OP_ATOMICSWAP:
      case IR::OP_ATOMICFETCHADD:
      case IR::OP_ATOMICFETCHSUB:
      case IR::OP_ATOMICFETCHAND:
      case IR::OP_ATOMICFETCHCLR:
      case IR::OP_ATOMICFETCHOR:
      case IR::OP_ATOMICFETCHXOR:
      case IR::OP_ATOMICFETCHNEG:
      case IR::OP_LOADCONTEXTINDEXED:
      case IR::OP_LOADCONTEXTPAIR:
      case IR::OP_DIV:
      case IR::OP_UDIV:
        ClearPendingStores();
        break;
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
        ActiveCount = 0;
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
