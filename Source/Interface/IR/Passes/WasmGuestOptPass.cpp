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
    // Z3-w310: Guard Sh < 64 so masked i64 shift counts (e.g. Sh==64 -> 0) are not misclassified as zext32.
    return TryGetConstValue(IR, Op->Src2, Sh) && Sh >= 32 && Sh < 64;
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
  case IR::OP_WASMMADD:
  case IR::OP_WASMADDRSCALEADD:
  case IR::OP_WASMROTXOR:
  case IR::OP_WASMXORMUL:
  case IR::OP_WASMMASKALU:
  case IR::OP_WASMSHIFTALU:
  case IR::OP_WASMBITSELECT:
  case IR::OP_WASMEXTENDALU:
  case IR::OP_WASMMINMAX:
  case IR::OP_WASMABS:
  case IR::OP_WASMTHREEWAYCMP:
    return H->Size == IR::OpSize::i32Bit;
  case IR::OP_WASMBITFIELDANDSHIFT:
    return H->Size == IR::OpSize::i32Bit ||
           (IR.GetOp<IR::IROp_WasmBitfieldAndShift>(Node)->Mask >> 32) == 0;
  default:
    return false;
  }
}
} // namespace

void NormalizeWasmAlgebraic(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  struct Walk3BlockRange {
    uint32_t Start;
    uint32_t Count;
  };
  // Z2 W555: Single thread_local scratch struct collapses 9 TLS vector guards into 1.
  struct AlgScratch {
    std::vector<IR::Ref> Nodes;
    std::vector<IR::Ref> ToRemove;
    std::vector<IR::Ref> Walk2Nodes;
    std::vector<IR::Ref> Walk3Nodes;
    std::vector<Walk3BlockRange> Walk3Blocks;
    std::vector<IR::Ref> Walk4Nodes;
    std::vector<IR::Ref> DeadConstCands;
    std::vector<IR::Ref> CandidateBFEs;
    std::vector<IR::Ref> BlkW3;
  };
  thread_local AlgScratch S;
  auto& Nodes = S.Nodes;
  auto& ToRemove = S.ToRemove;
  auto& Walk2Nodes = S.Walk2Nodes;
  auto& Walk3Nodes = S.Walk3Nodes;
  auto& Walk3Blocks = S.Walk3Blocks;
  auto& Walk4Nodes = S.Walk4Nodes;
  auto& DeadConstCands = S.DeadConstCands;
  Nodes.clear();
  ToRemove.clear();
  Walk2Nodes.clear();
  Walk3Nodes.clear();
  Walk3Blocks.clear();
  Walk4Nodes.clear();
  DeadConstCands.clear();

  // Exact BIT_IDENTICAL op-presence mask collected during Walk #1 (zero extra IR pass!).
  constexpr uint32_t RegHasBfe = 1u << 0;
  constexpr uint32_t RegHasConst = 1u << 1;
  constexpr uint32_t RegHasDeadConstCand = 1u << 2;
  constexpr uint32_t RegHasWalk3 = 1u << 3;
  uint32_t RegionMask = 0u;
  bool NeedFullWalk2 = false;
  bool NeedFullWalk4 = false;

  // Z2 W538: Single L1-hot OP_LAST+1 dispatch table replacing 4 per-node switches
  // in NormalizeWasmAlgebraic Walk #1 (100% bit-identical to original predicates).
  static constexpr size_t kAlgOpTableSize = static_cast<size_t>(IR::IROps::OP_LAST) + 1;
  constexpr uint8_t kAlgWalk1 = 1u << 0;
  constexpr uint8_t kAlgWalk3 = 1u << 1;
  constexpr uint8_t kAlgWalk2 = 1u << 2;
  constexpr uint8_t kAlgWalk4 = 1u << 3;
  constexpr uint8_t kAlgSpecial = 1u << 4;
  static constexpr auto kAlgOpFlags = []() constexpr {
    std::array<uint8_t, kAlgOpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t Bits) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kAlgOpTableSize) T[Idx] |= Bits;
    };
    // Special ops tracked in Walk #1 header check.
    Set(IR::OP_BFE, kAlgSpecial);
    Set(IR::OP_CONSTANT, kAlgSpecial);
    Set(IR::OP_ENTRYPOINTOFFSET, kAlgSpecial);
    Set(IR::OP_LOADNZCV, kAlgSpecial);
    // Exact 14 ops from IsWalk1Op.
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_OR, IR::OP_XOR, IR::OP_AND,
                         IR::OP_MUL, IR::OP_LSHL, IR::OP_LSHR, IR::OP_ASHR, IR::OP_BFE,
                         IR::OP_SELECT, IR::OP_SBFE, IR::OP_NEG, IR::OP_NOT}) {
      Set(Op, kAlgWalk1);
    }
    // Exact 16 ops from IsWalk3Op.
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_MUL, IR::OP_AND, IR::OP_OR,
                         IR::OP_XOR, IR::OP_ADDSHIFT, IR::OP_SUBSHIFT, IR::OP_LOADMEM,
                         IR::OP_LOADMEMTSO, IR::OP_STOREMEM, IR::OP_STOREMEMTSO,
                         IR::OP_VFADDSCALARINSERT, IR::OP_VFSUBSCALARINSERT,
                         IR::OP_VFADD, IR::OP_VFSUB}) {
      Set(Op, kAlgWalk3);
    }
    // Exact 35 ops from Walk2CheckArgs.
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_MUL, IR::OP_AND, IR::OP_OR,
                         IR::OP_XOR, IR::OP_LSHL, IR::OP_LSHR, IR::OP_ASHR, IR::OP_ROR,
                         IR::OP_ANDN, IR::OP_ADDSHIFT, IR::OP_SUBSHIFT, IR::OP_ORLSHL,
                         IR::OP_ORLSHR, IR::OP_ORNROR, IR::OP_ADDWITHFLAGS,
                         IR::OP_SUBWITHFLAGS, IR::OP_ADDNZCV, IR::OP_SUBNZCV,
                         IR::OP_CONDJUMP, IR::OP_SELECT, IR::OP_STOREMEM,
                         IR::OP_STOREMEMTSO, IR::OP_WASMMADD, IR::OP_WASMBITSELECT,
                         IR::OP_WASMXORMUL, IR::OP_WASMADDRSCALEADD, IR::OP_WASMROTXOR,
                         IR::OP_WASMMASKALU, IR::OP_WASMSHIFTALU, IR::OP_WASMMINMAX,
                         IR::OP_WASMTHREEWAYCMP, IR::OP_WASMBITFIELDANDSHIFT,
                         IR::OP_WASMABS}) {
      Set(Op, kAlgWalk2);
    }
    // Exact 24 ops from HasConstArgForWalk4.
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_AND, IR::OP_OR, IR::OP_XOR,
                         IR::OP_MUL, IR::OP_SUBNZCV, IR::OP_ADDNZCV, IR::OP_LSHL,
                         IR::OP_LSHR, IR::OP_ASHR, IR::OP_ROR, IR::OP_SUBWITHFLAGS,
                         IR::OP_ADDWITHFLAGS, IR::OP_TESTNZ, IR::OP_CONDJUMP,
                         IR::OP_NZCVSELECT, IR::OP_NZCVSELECTINCREMENT, IR::OP_SELECT,
                         IR::OP_COPY, IR::OP_STORECONTEXT, IR::OP_STOREMEM,
                         IR::OP_STOREMEMTSO, IR::OP_EXITFUNCTION}) {
      Set(Op, kAlgWalk4);
    }
    return T;
  }();

  // Z2 W555: Table-driven Walk2/Walk4 arg checks replacing 49 switch cases with 2 L1-hot byte lookups.
  constexpr uint8_t kW2Alu2 = 1u;
  constexpr uint8_t kW2Alu3 = 2u;
  constexpr uint8_t kW2Alu1 = 3u;
  constexpr uint8_t kW2Store = 4u;
  constexpr uint8_t kW2CondJump = 5u;
  constexpr uint8_t kW2Select = 6u;
  constexpr uint8_t kW2ThreeWay = 7u;
  static constexpr auto kWalk2ArgRule = []() constexpr {
    std::array<uint8_t, kAlgOpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t R) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kAlgOpTableSize) T[Idx] = R;
    };
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_MUL, IR::OP_AND, IR::OP_OR,
                         IR::OP_XOR, IR::OP_LSHL, IR::OP_LSHR, IR::OP_ASHR, IR::OP_ROR,
                         IR::OP_ANDN, IR::OP_ADDSHIFT, IR::OP_SUBSHIFT, IR::OP_ORLSHL,
                         IR::OP_ORLSHR, IR::OP_ORNROR, IR::OP_ADDWITHFLAGS,
                         IR::OP_SUBWITHFLAGS, IR::OP_ADDNZCV, IR::OP_SUBNZCV,
                         IR::OP_WASMADDRSCALEADD, IR::OP_WASMROTXOR, IR::OP_WASMMASKALU,
                         IR::OP_WASMSHIFTALU, IR::OP_WASMMINMAX}) {
      Set(Op, kW2Alu2);
    }
    for (IR::IROps Op : {IR::OP_WASMMADD, IR::OP_WASMBITSELECT, IR::OP_WASMXORMUL}) {
      Set(Op, kW2Alu3);
    }
    for (IR::IROps Op : {IR::OP_WASMBITFIELDANDSHIFT, IR::OP_WASMABS}) {
      Set(Op, kW2Alu1);
    }
    Set(IR::OP_STOREMEM, kW2Store);
    Set(IR::OP_STOREMEMTSO, kW2Store);
    Set(IR::OP_CONDJUMP, kW2CondJump);
    Set(IR::OP_SELECT, kW2Select);
    Set(IR::OP_WASMTHREEWAYCMP, kW2ThreeWay);
    return T;
  }();
  constexpr uint8_t kW4Arg01 = 1u;
  constexpr uint8_t kW4Arg1 = 2u;
  constexpr uint8_t kW4CondJump = 3u;
  constexpr uint8_t kW4NzcvSel = 4u;
  constexpr uint8_t kW4NzcvSelInc = 5u;
  constexpr uint8_t kW4Select = 6u;
  constexpr uint8_t kW4Copy = 7u;
  constexpr uint8_t kW4StoreCtx = 8u;
  constexpr uint8_t kW4StoreMem = 9u;
  constexpr uint8_t kW4StoreMemTSO = 10u;
  constexpr uint8_t kW4ExitFn = 11u;
  static constexpr auto kWalk4ArgRule = []() constexpr {
    std::array<uint8_t, kAlgOpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t R) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kAlgOpTableSize) T[Idx] = R;
    };
    for (IR::IROps Op : {IR::OP_ADD, IR::OP_SUB, IR::OP_AND, IR::OP_OR, IR::OP_XOR,
                         IR::OP_MUL, IR::OP_SUBNZCV, IR::OP_ADDNZCV}) {
      Set(Op, kW4Arg01);
    }
    for (IR::IROps Op : {IR::OP_LSHL, IR::OP_LSHR, IR::OP_ASHR, IR::OP_ROR,
                         IR::OP_SUBWITHFLAGS, IR::OP_ADDWITHFLAGS, IR::OP_TESTNZ}) {
      Set(Op, kW4Arg1);
    }
    Set(IR::OP_CONDJUMP, kW4CondJump);
    Set(IR::OP_NZCVSELECT, kW4NzcvSel);
    Set(IR::OP_NZCVSELECTINCREMENT, kW4NzcvSelInc);
    Set(IR::OP_SELECT, kW4Select);
    Set(IR::OP_COPY, kW4Copy);
    Set(IR::OP_STORECONTEXT, kW4StoreCtx);
    Set(IR::OP_STOREMEM, kW4StoreMem);
    Set(IR::OP_STOREMEMTSO, kW4StoreMemTSO);
    Set(IR::OP_EXITFUNCTION, kW4ExitFn);
    return T;
  }();

  auto Walk2CheckArgs = [&](const IR::IROp_Header* Header, IR::Ref Node) noexcept -> uint8_t {
    const uint8_t Rule = kWalk2ArgRule[static_cast<size_t>(Header->Op)];
    if (Rule == kW2Alu2) return (Header->Size == IR::OpSize::i32Bit) ? 2u : 0u;
    if (Rule == kW2Alu3) return (Header->Size == IR::OpSize::i32Bit) ? 3u : 0u;
    if (Rule == kW2Alu1) return (Header->Size == IR::OpSize::i32Bit) ? 1u : 0u;
    if (Rule == kW2Store) return (Header->Size <= IR::OpSize::i32Bit) ? 1u : 0u;
    if (Rule == kW2CondJump) {
      const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
      return (!CJ->FromNZCV && CJ->CompareSize == IR::OpSize::i32Bit) ? 2u : 0u;
    }
    if (Rule == kW2Select) {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(Node);
      return (Sel->Cond != IR::CondClass::AL && Sel->CompareSize == IR::OpSize::i32Bit) ? 2u : 0u;
    }
    if (Rule == kW2ThreeWay) {
      return (CurrentIR.GetOp<IR::IROp_WasmThreeWayCmp>(Node)->CompareSize == IR::OpSize::i32Bit) ? 2u : 0u;
    }
    return 0u;
  };
  auto HasConstArgForWalk4 = [&](const IR::IROp_Header* Header, IR::Ref Node) noexcept -> bool {
    auto IsConstWrap = [&](IR::OrderedNodeWrapper Arg) noexcept -> bool {
      if (Arg.IsInvalid() || !Arg.IsPointer()) return false;
      return CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Arg))->Op == IR::OP_CONSTANT;
    };
    const uint8_t Rule = kWalk4ArgRule[static_cast<size_t>(Header->Op)];
    if (Rule == kW4Arg01) return IsConstWrap(Header->Args[0]) || IsConstWrap(Header->Args[1]);
    if (Rule == kW4Arg1) return IsConstWrap(Header->Args[1]);
    switch (Rule) {
    case kW4CondJump: {
      const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
      return IsConstWrap(CJ->Cmp1) || IsConstWrap(CJ->Cmp2);
    }
    case kW4NzcvSel: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_NZCVSelect>(Node);
      return IsConstWrap(Sel->TrueVal) || IsConstWrap(Sel->FalseVal);
    }
    case kW4NzcvSelInc: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_NZCVSelectIncrement>(Node);
      return IsConstWrap(Sel->TrueVal) || IsConstWrap(Sel->FalseVal);
    }
    case kW4Select: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(Node);
      return IsConstWrap(Sel->Cmp2) || IsConstWrap(Sel->TrueVal) || IsConstWrap(Sel->FalseVal);
    }
    case kW4Copy:
      return IsConstWrap(CurrentIR.GetOp<IR::IROp_Copy>(Node)->Source);
    case kW4StoreCtx: {
      const auto* SC = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
      return SC->Class == IR::RegClass::GPR && IsConstWrap(SC->Value);
    }
    case kW4StoreMem: {
      const auto* SM = CurrentIR.GetOp<IR::IROp_StoreMem>(Node);
      return SM->Class == IR::RegClass::GPR && IsConstWrap(SM->Value);
    }
    case kW4StoreMemTSO: {
      const auto* SM = CurrentIR.GetOp<IR::IROp_StoreMemTSO>(Node);
      return SM->Class == IR::RegClass::GPR && IsConstWrap(SM->Value);
    }
    case kW4ExitFn:
      return IsConstWrap(CurrentIR.GetOp<IR::IROp_ExitFunction>(Node)->NewRIP);
    default:
      return false;
    }
  };
  auto IsInList = [](const std::vector<IR::Ref>& List, IR::Ref Target) noexcept -> bool {
    for (IR::Ref R : List) {
      if (R == Target) return true;
    }
    return false;
  };
  auto FilterRemoved = [&](std::vector<IR::Ref>& Vec) {
    if (ToRemove.empty() || Vec.empty()) return;
    size_t Out = 0;
    if (ToRemove.size() == 1u) {
      const IR::Ref Single = ToRemove[0];
      for (IR::Ref R : Vec) {
        if (R != Single) Vec[Out++] = R;
      }
    } else if (ToRemove.size() > 8u) {
      for (IR::Ref R : Vec) {
        if (!std::binary_search(ToRemove.begin(), ToRemove.end(), R)) Vec[Out++] = R;
      }
    } else {
      for (IR::Ref R : Vec) {
        if (!IsInList(ToRemove, R)) Vec[Out++] = R;
      }
    }
    Vec.resize(Out);
  };

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    Nodes.clear();
    const uint32_t W3Start = static_cast<uint32_t>(Walk3Nodes.size());
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      const IR::IROps Op = Header->Op;
      const size_t OpIdx = static_cast<size_t>(Op);
      const uint8_t Flags = (OpIdx < kAlgOpTableSize) ? kAlgOpFlags[OpIdx] : 0u;
      if (Flags == 0u) {
        continue;
      }
      if ((Flags & kAlgSpecial) != 0u) {
        if (Op == IR::OP_BFE) {
          RegionMask |= RegHasBfe;
        } else if (Op == IR::OP_CONSTANT) {
          RegionMask |= RegHasConst | RegHasDeadConstCand;
          DeadConstCands.push_back(Node);
          continue;
        } else if (Op == IR::OP_ENTRYPOINTOFFSET || Op == IR::OP_LOADNZCV) {
          RegionMask |= RegHasDeadConstCand;
          DeadConstCands.push_back(Node);
          continue;
        }
      }
      if ((Flags & kAlgWalk3) != 0u) {
        RegionMask |= RegHasWalk3;
        Walk3Nodes.push_back(Node);
      }
      // Z2 W575: Gate Walk2/Walk4 arg-deref probes on RegHasBfe/RegHasConst (SSA defs precede uses).
      if ((Flags & kAlgWalk2) != 0u && (RegionMask & RegHasBfe) != 0u) {
        if (const uint8_t CheckArgs = Walk2CheckArgs(Header, Node); CheckArgs != 0u) {
          for (uint8_t ArgIdx = 0; ArgIdx < CheckArgs; ++ArgIdx) {
            const auto Arg = Header->Args[ArgIdx];
            if (!Arg.IsInvalid() && Arg.IsPointer() &&
                CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(Arg))->Op == IR::OP_BFE) {
              Walk2Nodes.push_back(Node);
              break;
            }
          }
        }
      }
      if ((Flags & kAlgWalk4) != 0u && (RegionMask & RegHasConst) != 0u &&
          HasConstArgForWalk4(Header, Node)) {
        Walk4Nodes.push_back(Node);
      }
      if ((Flags & kAlgWalk1) != 0u &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
        Nodes.push_back(Node);
      }
    }
    if (Walk3Nodes.size() > W3Start) {
      Walk3Blocks.push_back({W3Start, static_cast<uint32_t>(Walk3Nodes.size() - W3Start)});
    }

    auto ReplaceAndTrack = [&](IR::Ref OldNode, IR::Ref NewNode) {
      const IR::IROps NewOp = CurrentIR.GetOp<IR::IROp_Header>(NewNode)->Op;
      if (NewOp == IR::OP_CONSTANT) NeedFullWalk4 = true;
      if (NewOp == IR::OP_BFE) NeedFullWalk2 = true;
      IREmit->ReplaceUsesWithAfter(OldNode, NewNode, OldNode);
      ToRemove.push_back(OldNode);
    };

    for (IR::Ref Node : Nodes) {
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);

      auto TryIdentity = [&](IR::OrderedNodeWrapper Src1, IR::OrderedNodeWrapper Src2,
                             bool HasC1, uint64_t C1, bool HasC2, uint64_t C2,
                             bool AllowCommutativeZero) {
        if (Src1.IsInvalid() || !Src1.IsPointer() || Src2.IsInvalid() || !Src2.IsPointer()) {
          return false;
        }
        if (HasC2 && C2 == 0) {
          IR::Ref S1 = CurrentIR.GetNode(Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            ReplaceAndTrack(Node, S1);
            return true;
          }
        }
        if (AllowCommutativeZero && HasC1 && C1 == 0) {
          IR::Ref S2 = CurrentIR.GetNode(Src2);
          if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
            ReplaceAndTrack(Node, S2);
            return true;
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
        RegionMask |= RegHasConst | RegHasDeadConstCand;
        DeadConstCands.push_back(C.Node);
        NeedFullWalk4 = true;
        IREmit->ReplaceUsesWithAfter(Node, C.Node, Node);
        ToRemove.push_back(Node);
        CurrentIR = IREmit->ViewIR();
      };

      // Z2 W579: Probe TryGetConstValue at most once per operand across all 9
      // binary Walk1 ops (exact same branch order, eliminates 2x-4x repeated
      // GetNode/GetOp header dereferences per op).
      switch (Header->Op) {
      case IR::OP_ADD: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Add>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 + C2);
        } else {
          TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, true);
        }
        break;
      }
      case IR::OP_SUB: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Sub>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 - C2);
        } else if (!TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, false)) {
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
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 | C2);
        } else if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
                   CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            ReplaceAndTrack(Node, S1);
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, true);
        }
        break;
      }
      case IR::OP_XOR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Xor>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 ^ C2);
        } else if (!TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, true)) {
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
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        const uint64_t AllOnes = (Header->Size == IR::OpSize::i32Bit) ? 0xFFFFFFFFULL : ~0ULL;
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 & C2);
        } else if ((HasC2 && C2 == 0) || (HasC1 && C1 == 0)) {
          EmitFoldedConst(0);
        } else if (HasC2 && (C2 & AllOnes) == AllOnes && Op->Src1.IsPointer()) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            ReplaceAndTrack(Node, S1);
          }
        } else if (HasC1 && (C1 & AllOnes) == AllOnes && Op->Src2.IsPointer()) {
          IR::Ref S2 = CurrentIR.GetNode(Op->Src2);
          if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
            ReplaceAndTrack(Node, S2);
          }
        } else if (Op->Src1.IsPointer() && Op->Src2.IsPointer() &&
                   CurrentIR.GetNode(Op->Src1) == CurrentIR.GetNode(Op->Src2)) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            ReplaceAndTrack(Node, S1);
          }
        }
        break;
      }
      case IR::OP_MUL: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Mul>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          EmitFoldedConst(C1 * C2);
        } else if ((HasC2 && C2 == 0) || (HasC1 && C1 == 0)) {
          EmitFoldedConst(0);
        } else if (HasC2 && C2 == 1 && Op->Src1.IsPointer()) {
          IR::Ref S1 = CurrentIR.GetNode(Op->Src1);
          if (CurrentIR.GetOp<IR::IROp_Header>(S1)->Size == Header->Size) {
            ReplaceAndTrack(Node, S1);
          }
        } else if (HasC1 && C1 == 1 && Op->Src2.IsPointer()) {
          IR::Ref S2 = CurrentIR.GetNode(Op->Src2);
          if (CurrentIR.GetOp<IR::IROp_Header>(S2)->Size == Header->Size) {
            ReplaceAndTrack(Node, S2);
          }
        }
        break;
      }
      case IR::OP_LSHL: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshl>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(C1) << (C2 & 31));
          } else {
            EmitFoldedConst(C1 << (C2 & 63));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, false);
        }
        break;
      }
      case IR::OP_LSHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Lshr>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(C1) >> (C2 & 31));
          } else {
            EmitFoldedConst(C1 >> (C2 & 63));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, false);
        }
        break;
      }
      case IR::OP_ASHR: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Ashr>(Node);
        uint64_t C1 = 0, C2 = 0;
        const bool HasC1 = TryGetConstValue(CurrentIR, Op->Src1, C1);
        const bool HasC2 = TryGetConstValue(CurrentIR, Op->Src2, C2);
        if (HasC1 && HasC2) {
          if (Header->Size == IR::OpSize::i32Bit) {
            EmitFoldedConst(static_cast<uint32_t>(static_cast<int32_t>(C1) >> (C2 & 31)));
          } else {
            EmitFoldedConst(static_cast<uint64_t>(static_cast<int64_t>(C1) >> (C2 & 63)));
          }
        } else {
          TryIdentity(Op->Src1, Op->Src2, HasC1, C1, HasC2, C2, false);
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
            ReplaceAndTrack(Node, SrcNode);
          } else if (SrcH->Op == IR::OP_BFE && CurrentIR.GetOp<IR::IROp_Bfe>(SrcNode)->lsb == 0 &&
                     CurrentIR.GetOp<IR::IROp_Bfe>(SrcNode)->Width <= Op->Width &&
                     SrcH->Size == Header->Size) {
            ReplaceAndTrack(Node, SrcNode);
          } else if ((SrcH->Op == IR::OP_LOADMEM || SrcH->Op == IR::OP_LOADMEMTSO ||
                      SrcH->Op == IR::OP_WASMLOADMEM || SrcH->Op == IR::OP_WASMLOADMEMTSO) &&
                     SizeBytes(SrcH->Size) * 8 <= Op->Width) {
            ReplaceAndTrack(Node, SrcNode);
          }
        }
        break;
      }
      case IR::OP_SELECT: {
        const auto* Op = CurrentIR.GetOp<IR::IROp_Select>(Node);
        if (Op->Cond == IR::CondClass::AL && Op->TrueVal.IsPointer()) {
          IR::Ref T = CurrentIR.GetNode(Op->TrueVal);
          if (CurrentIR.GetOp<IR::IROp_Header>(T)->Size == Header->Size) {
            ReplaceAndTrack(Node, T);
          }
        } else if (Op->TrueVal.IsPointer() && Op->FalseVal.IsPointer() &&
                   CurrentIR.GetNode(Op->TrueVal) == CurrentIR.GetNode(Op->FalseVal)) {
          IR::Ref T = CurrentIR.GetNode(Op->TrueVal);
          if (CurrentIR.GetOp<IR::IROp_Header>(T)->Size == Header->Size) {
            ReplaceAndTrack(Node, T);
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
              ReplaceAndTrack(Node, SrcNode);
            }
          } else if (SrcH->Op == IR::OP_BFE && Op->Width <= 32) {
            const auto* Inner = CurrentIR.GetOp<IR::IROp_Bfe>(SrcNode);
            if (Inner->lsb == 0 && Inner->Width >= Op->Width && Inner->Src.IsPointer()) {
              IR::Ref InnerSrc = CurrentIR.GetNode(Inner->Src);
              const IR::IROps InnerSrcOp = CurrentIR.GetOp<IR::IROp_Header>(InnerSrc)->Op;
              if (InnerSrcOp == IR::OP_CONSTANT) NeedFullWalk4 = true;
              if (InnerSrcOp == IR::OP_BFE) NeedFullWalk2 = true;
              IREmit->ReplaceNodeArgument(Node, 0, InnerSrc);
              if (SrcNode->GetUses() == 0) {
                ToRemove.push_back(SrcNode);
              }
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

  const bool Walk1HadRemove = !ToRemove.empty();
  if (Walk1HadRemove) {
    if (ToRemove.size() > 8u) {
      std::sort(ToRemove.begin(), ToRemove.end());
    }
    FilterRemoved(Walk2Nodes);
    // Z2 W531: Filter Walk3Nodes while preserving exact per-block Walk3Blocks ranges
    // (eliminates redundant full-IR BlkW3 re-scan whenever Walk #1 removes any node).
    if (!Walk3Blocks.empty() && !Walk3Nodes.empty()) {
      const bool UseSingle = ToRemove.size() == 1u;
      const IR::Ref Single = UseSingle ? ToRemove[0] : nullptr;
      const bool UseBin = ToRemove.size() > 8u;
      size_t NewNodeOut = 0;
      size_t NewBlkOut = 0;
      for (const auto& Range : Walk3Blocks) {
        const uint32_t NewStart = static_cast<uint32_t>(NewNodeOut);
        for (uint32_t K = 0; K < Range.Count; ++K) {
          const IR::Ref R = Walk3Nodes[Range.Start + K];
          const bool Removed = UseSingle
            ? (R == Single)
            : (UseBin
                 ? std::binary_search(ToRemove.begin(), ToRemove.end(), R)
                 : IsInList(ToRemove, R));
          if (!Removed) {
            Walk3Nodes[NewNodeOut++] = R;
          }
        }
        const uint32_t NewCount = static_cast<uint32_t>(NewNodeOut) - NewStart;
        if (NewCount != 0u) {
          Walk3Blocks[NewBlkOut++] = {NewStart, NewCount};
        }
      }
      Walk3Nodes.resize(NewNodeOut);
      Walk3Blocks.resize(NewBlkOut);
    }
    FilterRemoved(Walk4Nodes);
    FilterRemoved(DeadConstCands);
  }
  for (IR::Ref Node : ToRemove) {
    IREmit->Remove(Node);
  }
  ToRemove.clear();

  // Strip redundant OP_BFE(32, 0, Src) from 32-bit operand consumers.
  // Walk #1 never emits OP_BFE, so skipping when RegHasBfe==0 is exact BIT_IDENTICAL.
  if ((RegionMask & RegHasBfe) && (NeedFullWalk2 || !Walk2Nodes.empty())) {
  CurrentIR = IREmit->ViewIR();
  auto& CandidateBFEs = S.CandidateBFEs;
  CandidateBFEs.clear();
  auto StripBfeConsumer = [&](IR::Ref Node) {
    const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
    const uint8_t CheckArgs = Walk2CheckArgs(Header, Node);
    for (uint8_t ArgIdx = 0; ArgIdx < CheckArgs; ++ArgIdx) {
      const auto Arg = Header->Args[ArgIdx];
      if (Arg.IsInvalid() || !Arg.IsPointer()) continue;
      IR::Ref ArgNode = CurrentIR.GetNode(Arg);
      const auto* ArgHeader = CurrentIR.GetOp<IR::IROp_Header>(ArgNode);
      if (ArgHeader->Op == IR::OP_BFE) {
        const auto* Bfe = CurrentIR.GetOp<IR::IROp_Bfe>(ArgNode);
        if (Bfe->Width == 32 && Bfe->lsb == 0 && Bfe->Src.IsPointer()) {
          IR::Ref SrcRef = CurrentIR.GetNode(Bfe->Src);
          if (CurrentIR.GetOp<IR::IROp_Header>(SrcRef)->Op == IR::OP_CONSTANT) {
            NeedFullWalk4 = true;
          }
          IREmit->ReplaceNodeArgument(Node, ArgIdx, SrcRef);
          CandidateBFEs.push_back(ArgNode);
          CurrentIR = IREmit->ViewIR();
        }
      }
    }
  };
  if (NeedFullWalk2) {
    for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
      Nodes.clear();
      for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
        Nodes.push_back(Node);
      }
      for (IR::Ref Node : Nodes) {
        StripBfeConsumer(Node);
      }
    }
  } else {
    for (IR::Ref Node : Walk2Nodes) {
      StripBfeConsumer(Node);
    }
  }

  std::sort(CandidateBFEs.begin(), CandidateBFEs.end());
  CandidateBFEs.erase(std::unique(CandidateBFEs.begin(), CandidateBFEs.end()), CandidateBFEs.end());
  for (IR::Ref BfeNode : CandidateBFEs) {
    if (BfeNode->GetUses() == 0) {
      IREmit->Remove(BfeNode);
    }
  }
  } // if ((RegionMask & RegHasBfe) && ...)

  // Cross-arch Wasm IR fusion:
  // 1) Add(Mul(a, b), c) / Add(c, Mul(a, b)) / Sub(c, Mul(a, b)) -> WasmMAdd
  // 2) Add(AddShift(Base, Index, LSL, Shift), Const(Disp)) -> WasmAddrScaleAdd
  // Walk #1 and Walk #2 never emit any Walk #3 root op, so skipping when RegHasWalk3==0 is exact BIT_IDENTICAL.
  if (RegionMask & RegHasWalk3) {
  CurrentIR = IREmit->ViewIR();
  // Note: Walk3Blocks preserves exact per-block Nodes spans for the intra-block OP_MUL check below.
  // If Walk #1 removed any node, fall back to a clean block scan so Walk3Blocks spans stay exact.
  const bool UseCachedWalk3 = !Walk3Blocks.empty() && !Walk3Nodes.empty();
  auto RunWalk3Block = [&](const IR::Ref* BlockPtr, size_t BlockCount) {
    // Z2 W555: Iterate BlockPtr directly (zero copy into Nodes per block).
    for (size_t W3K = 0; W3K < BlockCount; ++W3K) {
      const IR::Ref Node = BlockPtr[W3K];
      const size_t PrevToRem = ToRemove.size();
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      if (Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit &&
          Header->Size != IR::OpSize::i128Bit) {
        continue;
      }
      if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
      if (Header->Size == IR::OpSize::i64Bit &&
          (Header->Op == IR::OP_ADDSHIFT || Header->Op == IR::OP_SUBSHIFT) &&
          Header->Args[0].IsPointer() && Header->Args[1].IsPointer()) {
        const bool IsSub = (Header->Op == IR::OP_SUBSHIFT);
        const auto* ShiftOp = IsSub
            ? static_cast<const IR::IROp_AddShift*>(nullptr)
            : CurrentIR.GetOp<IR::IROp_AddShift>(Node);
        const IR::ShiftType ShiftKind = IsSub
            ? CurrentIR.GetOp<IR::IROp_SubShift>(Node)->Shift
            : ShiftOp->Shift;
        const uint8_t ShiftAmt = IsSub
            ? CurrentIR.GetOp<IR::IROp_SubShift>(Node)->ShiftAmount
            : ShiftOp->ShiftAmount;
        const IR::OrderedNodeWrapper Src1Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_SubShift>(Node)->Src1
            : ShiftOp->Src1;
        const IR::OrderedNodeWrapper Src2Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_SubShift>(Node)->Src2
            : ShiftOp->Src2;
        if (ShiftKind == IR::ShiftType::LSL && ShiftAmt < 64 && Src1Wrap.IsPointer() && Src2Wrap.IsPointer()) {
          IR::Ref BfeRef = CurrentIR.GetNode(Src2Wrap);
          const auto* BfeH = CurrentIR.GetOp<IR::IROp_Header>(BfeRef);
          if (BfeRef->GetUses() == 1 &&
              (BfeH->Op == IR::OP_BFE || BfeH->Op == IR::OP_SBFE) &&
              BfeH->Size == IR::OpSize::i64Bit) {
            uint8_t Width = 0;
            uint8_t Lsb = 0;
            IR::OrderedNodeWrapper ExtSrcWrap;
            if (BfeH->Op == IR::OP_BFE) {
              const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(BfeRef);
              Width = B->Width;
              Lsb = B->lsb;
              ExtSrcWrap = B->Src;
            } else {
              const auto* S = CurrentIR.GetOp<IR::IROp_Sbfe>(BfeRef);
              Width = S->Width;
              Lsb = S->lsb;
              ExtSrcWrap = S->Src;
            }
            uint8_t ExtKind = 255;
            if (Lsb == 0 && ExtSrcWrap.IsPointer()) {
              if (BfeH->Op == IR::OP_BFE) {
                if (Width == 8) ExtKind = 0;
                else if (Width == 16) ExtKind = 1;
                else if (Width == 32) ExtKind = 2;
              } else {
                if (Width == 8) ExtKind = 3;
                else if (Width == 16) ExtKind = 4;
                else if (Width == 32) ExtKind = 5;
              }
            }
            if (ExtKind <= 5) {
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmExtendALU(
                  IR::OpSize::i64Bit, CurrentIR.GetNode(Src1Wrap), CurrentIR.GetNode(ExtSrcWrap),
                  ExtKind, ShiftAmt, IsSub ? 1 : 0);
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(BfeRef);
              continue;
            }
          }
        }
      }
      if (Header->Size == IR::OpSize::i64Bit &&
          (Header->Op == IR::OP_ADD || Header->Op == IR::OP_SUB || Header->Op == IR::OP_AND ||
           Header->Op == IR::OP_OR || Header->Op == IR::OP_XOR) &&
          Header->Args[0].IsPointer() && Header->Args[1].IsPointer()) {
        const uint8_t ExtAluOp =
            Header->Op == IR::OP_ADD ? 0 :
            Header->Op == IR::OP_SUB ? 1 :
            Header->Op == IR::OP_AND ? 2 :
            Header->Op == IR::OP_OR ? 3 : 4;
        auto TryFuseExtendALU = [&](IR::OrderedNodeWrapper BaseW, IR::OrderedNodeWrapper ExtW) -> bool {
          if (!BaseW.IsPointer() || !ExtW.IsPointer()) return false;
          IR::Ref ExtOrShRef = CurrentIR.GetNode(ExtW);
          const auto* ExtOrShH = CurrentIR.GetOp<IR::IROp_Header>(ExtOrShRef);
          if (ExtOrShRef->GetUses() != 1 || ExtOrShH->Size != IR::OpSize::i64Bit) return false;

          IR::Ref ShRef = nullptr;
          IR::Ref BfeRef = ExtOrShRef;
          uint64_t ShiftAmt = 0;
          if (ExtOrShH->Op == IR::OP_LSHL) {
            const auto* Lshl = CurrentIR.GetOp<IR::IROp_Lshl>(ExtOrShRef);
            if (!Lshl->Src1.IsPointer() || !TryGetConstValue(CurrentIR, Lshl->Src2, ShiftAmt) || ShiftAmt >= 64) {
              return false;
            }
            ShRef = ExtOrShRef;
            BfeRef = CurrentIR.GetNode(Lshl->Src1);
            if (BfeRef->GetUses() != 1) return false;
          }

          const auto* BfeH = CurrentIR.GetOp<IR::IROp_Header>(BfeRef);
          if ((BfeH->Op != IR::OP_BFE && BfeH->Op != IR::OP_SBFE) || BfeH->Size != IR::OpSize::i64Bit) {
            return false;
          }
          uint8_t Width = 0;
          uint8_t Lsb = 0;
          IR::OrderedNodeWrapper SrcWrap;
          if (BfeH->Op == IR::OP_BFE) {
            const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(BfeRef);
            Width = B->Width;
            Lsb = B->lsb;
            SrcWrap = B->Src;
          } else {
            const auto* S = CurrentIR.GetOp<IR::IROp_Sbfe>(BfeRef);
            Width = S->Width;
            Lsb = S->lsb;
            SrcWrap = S->Src;
          }
          if (Lsb != 0 || !SrcWrap.IsPointer()) return false;
          uint8_t ExtKind = 255;
          if (BfeH->Op == IR::OP_BFE) {
            if (Width == 8) ExtKind = 0;
            else if (Width == 16) ExtKind = 1;
            else if (Width == 32) ExtKind = 2;
          } else {
            if (Width == 8) ExtKind = 3;
            else if (Width == 16) ExtKind = 4;
            else if (Width == 32) ExtKind = 5;
          }
          if (ExtKind > 5) return false;

          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmExtendALU(
              IR::OpSize::i64Bit, CurrentIR.GetNode(BaseW), CurrentIR.GetNode(SrcWrap),
              ExtKind, static_cast<uint8_t>(ShiftAmt), ExtAluOp);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          if (ShRef != nullptr) ToRemove.push_back(ShRef);
          ToRemove.push_back(BfeRef);
          return true;
        };
        const bool FusedExt = (Header->Op == IR::OP_SUB)
            ? TryFuseExtendALU(Header->Args[0], Header->Args[1])
            : (TryFuseExtendALU(Header->Args[0], Header->Args[1]) ||
               TryFuseExtendALU(Header->Args[1], Header->Args[0]));
        if (FusedExt) {
          continue;
        }
      }
      if (Header->Op == IR::OP_ADD) {
        const auto* AddOp = CurrentIR.GetOp<IR::IROp_Add>(Node);
        auto TryFuseMAdd = [&](IR::OrderedNodeWrapper MulWrap, IR::OrderedNodeWrapper AddendWrap) -> bool {
          if (MulWrap.IsInvalid() || !MulWrap.IsPointer() || AddendWrap.IsInvalid() || !AddendWrap.IsPointer()) {
            return false;
          }
          IR::Ref MulRef = CurrentIR.GetNode(MulWrap);
          const auto* MulH = CurrentIR.GetOp<IR::IROp_Header>(MulRef);
          if (MulH->Op != IR::OP_MUL || MulH->Size != Header->Size || MulRef->GetUses() != 1) {
            return false;
          }
          const auto* MulOp = CurrentIR.GetOp<IR::IROp_Mul>(MulRef);
          if (!MulOp->Src1.IsPointer() || !MulOp->Src2.IsPointer()) {
            return false;
          }
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmMAdd(
              Header->Size, CurrentIR.GetNode(MulOp->Src1), CurrentIR.GetNode(MulOp->Src2),
              CurrentIR.GetNode(AddendWrap), false);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(MulRef);
          return true;
        };
        if (TryFuseMAdd(AddOp->Src1, AddOp->Src2) || TryFuseMAdd(AddOp->Src2, AddOp->Src1)) {
          continue;
        }
        auto TryFuseAddrScale = [&](IR::OrderedNodeWrapper InnerWrap, IR::OrderedNodeWrapper DispWrap) -> bool {
          if (InnerWrap.IsInvalid() || !InnerWrap.IsPointer()) {
            return false;
          }
          uint64_t DispRaw = 0;
          if (!TryGetConstValue(CurrentIR, DispWrap, DispRaw)) {
            return false;
          }
          const int64_t DispSigned = (Header->Size == IR::OpSize::i32Bit)
              ? static_cast<int64_t>(static_cast<int32_t>(DispRaw))
              : static_cast<int64_t>(DispRaw);
          if (DispSigned < INT32_MIN || DispSigned > INT32_MAX) {
            return false;
          }
          IR::Ref InnerRef = CurrentIR.GetNode(InnerWrap);
          const auto* InnerH = CurrentIR.GetOp<IR::IROp_Header>(InnerRef);
          if (InnerH->Size != Header->Size || InnerRef->GetUses() != 1) {
            return false;
          }
          if (InnerH->Op == IR::OP_ADDSHIFT) {
            const auto* AS = CurrentIR.GetOp<IR::IROp_AddShift>(InnerRef);
            if (AS->Shift == IR::ShiftType::LSL && AS->ShiftAmount < (Header->Size == IR::OpSize::i32Bit ? 32 : 64) &&
                AS->Src1.IsPointer() && AS->Src2.IsPointer()) {
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmAddrScaleAdd(
                  Header->Size, CurrentIR.GetNode(AS->Src1), CurrentIR.GetNode(AS->Src2),
                  AS->ShiftAmount, static_cast<int32_t>(DispSigned));
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(InnerRef);
              return true;
            }
          }
          if (InnerH->Op == IR::OP_ADD) {
            const auto* InnerAdd = CurrentIR.GetOp<IR::IROp_Add>(InnerRef);
            auto TryMatchBaseLshl = [&](IR::OrderedNodeWrapper BaseW, IR::OrderedNodeWrapper ShW) -> bool {
              if (!BaseW.IsPointer() || !ShW.IsPointer()) return false;
              IR::Ref ShRef = CurrentIR.GetNode(ShW);
              const auto* ShH = CurrentIR.GetOp<IR::IROp_Header>(ShRef);
              if (ShH->Op != IR::OP_LSHL || ShH->Size != Header->Size || ShRef->GetUses() != 1) return false;
              const auto* Lshl = CurrentIR.GetOp<IR::IROp_Lshl>(ShRef);
              uint64_t ShiftAmt = 0;
              if (!Lshl->Src1.IsPointer() || !TryGetConstValue(CurrentIR, Lshl->Src2, ShiftAmt)) return false;
              const uint64_t MaxSh = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
              if (ShiftAmt >= MaxSh) return false;
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmAddrScaleAdd(
                  Header->Size, CurrentIR.GetNode(BaseW), CurrentIR.GetNode(Lshl->Src1),
                  static_cast<uint8_t>(ShiftAmt), static_cast<int32_t>(DispSigned));
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(InnerRef);
              ToRemove.push_back(ShRef);
              return true;
            };
            if (TryMatchBaseLshl(InnerAdd->Src1, InnerAdd->Src2) ||
                TryMatchBaseLshl(InnerAdd->Src2, InnerAdd->Src1)) {
              return true;
            }
          }
          return false;
        };
        if (TryFuseAddrScale(AddOp->Src1, AddOp->Src2) || TryFuseAddrScale(AddOp->Src2, AddOp->Src1)) {
          continue;
        }
        auto TryFuseBaseLshlZeroDisp = [&](IR::OrderedNodeWrapper BaseW, IR::OrderedNodeWrapper ShW) -> bool {
          if (!BaseW.IsPointer() || !ShW.IsPointer()) return false;
          IR::Ref ShRef = CurrentIR.GetNode(ShW);
          const auto* ShH = CurrentIR.GetOp<IR::IROp_Header>(ShRef);
          if (ShH->Op != IR::OP_LSHL || ShH->Size != Header->Size || ShRef->GetUses() != 1) return false;
          const auto* Lshl = CurrentIR.GetOp<IR::IROp_Lshl>(ShRef);
          uint64_t ShiftAmt = 0;
          if (!Lshl->Src1.IsPointer() || !TryGetConstValue(CurrentIR, Lshl->Src2, ShiftAmt)) return false;
          const uint64_t MaxSh = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
          if (ShiftAmt >= MaxSh) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmAddrScaleAdd(
              Header->Size, CurrentIR.GetNode(BaseW), CurrentIR.GetNode(Lshl->Src1),
              static_cast<uint8_t>(ShiftAmt), 0);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(ShRef);
          return true;
        };
        if (TryFuseBaseLshlZeroDisp(AddOp->Src1, AddOp->Src2) ||
            TryFuseBaseLshlZeroDisp(AddOp->Src2, AddOp->Src1)) {
          continue;
        }
        auto TryFuseAddShiftRight = [&](IR::OrderedNodeWrapper OtherWrap, IR::OrderedNodeWrapper ShWrap) -> bool {
          if (OtherWrap.IsInvalid() || !OtherWrap.IsPointer() || ShWrap.IsInvalid() || !ShWrap.IsPointer()) {
            return false;
          }
          IR::Ref ShRef = CurrentIR.GetNode(ShWrap);
          const auto* ShH = CurrentIR.GetOp<IR::IROp_Header>(ShRef);
          if ((ShH->Op != IR::OP_LSHR && ShH->Op != IR::OP_ASHR) || ShH->Size != Header->Size || ShRef->GetUses() != 1) {
            return false;
          }
          const uint8_t ShiftKind = (ShH->Op == IR::OP_LSHR) ? 1 : 2;
          IR::OrderedNodeWrapper ShSrc1 = ShH->Args[0];
          IR::OrderedNodeWrapper ShSrc2 = ShH->Args[1];
          uint64_t ShiftAmt = 0;
          if (ShSrc1.IsInvalid() || !ShSrc1.IsPointer() || !TryGetConstValue(CurrentIR, ShSrc2, ShiftAmt)) {
            return false;
          }
          const uint64_t MaxSh = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
          if (ShiftAmt == 0 || ShiftAmt >= MaxSh) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmShiftALU(
              Header->Size, CurrentIR.GetNode(OtherWrap), CurrentIR.GetNode(ShSrc1),
              ShiftKind, static_cast<uint8_t>(ShiftAmt), 0);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(ShRef);
          return true;
        };
        if (TryFuseAddShiftRight(AddOp->Src1, AddOp->Src2) || TryFuseAddShiftRight(AddOp->Src2, AddOp->Src1)) {
          continue;
        }
      } else if (Header->Op == IR::OP_AND) {
        const auto* AndOp = CurrentIR.GetOp<IR::IROp_And>(Node);
        auto TryFuseBitfield = [&](IR::OrderedNodeWrapper ShiftWrap, IR::OrderedNodeWrapper MaskWrap) -> bool {
          if (ShiftWrap.IsInvalid() || !ShiftWrap.IsPointer()) return false;
          uint64_t Mask = 0;
          if (!TryGetConstValue(CurrentIR, MaskWrap, Mask)) return false;
          IR::Ref ShRef = CurrentIR.GetNode(ShiftWrap);
          const auto* ShH = CurrentIR.GetOp<IR::IROp_Header>(ShRef);
          if (ShH->Op != IR::OP_LSHR || ShH->Size != Header->Size || ShRef->GetUses() != 1) return false;
          const auto* Lshr = CurrentIR.GetOp<IR::IROp_Lshr>(ShRef);
          uint64_t ShiftAmt = 0;
          if (!Lshr->Src1.IsPointer() || !TryGetConstValue(CurrentIR, Lshr->Src2, ShiftAmt)) return false;
          const uint64_t MaxSh = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
          if (ShiftAmt >= MaxSh) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmBitfieldAndShift(
              Header->Size, CurrentIR.GetNode(Lshr->Src1), static_cast<uint8_t>(ShiftAmt), Mask);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(ShRef);
          return true;
        };
        if (TryFuseBitfield(AndOp->Src1, AndOp->Src2) || TryFuseBitfield(AndOp->Src2, AndOp->Src1)) {
          continue;
        }
      } else if (Header->Op == IR::OP_XOR) {
        const auto* XorOp = CurrentIR.GetOp<IR::IROp_Xor>(Node);
        auto TryFuseAddSignAbs = [&](IR::OrderedNodeWrapper AddWrap, IR::OrderedNodeWrapper SignWrap) -> bool {
          if (AddWrap.IsInvalid() || !AddWrap.IsPointer() || SignWrap.IsInvalid() || !SignWrap.IsPointer()) {
            return false;
          }
          IR::Ref AddRef = CurrentIR.GetNode(AddWrap);
          IR::Ref SignRef = CurrentIR.GetNode(SignWrap);
          const auto* AddH = CurrentIR.GetOp<IR::IROp_Header>(AddRef);
          const auto* SignH = CurrentIR.GetOp<IR::IROp_Header>(SignRef);
          if (AddH->Op != IR::OP_ADD || AddH->Size != Header->Size || AddRef->GetUses() != 1 ||
              SignH->Size != Header->Size || (SignH->Op != IR::OP_ASHR && SignH->Op != IR::OP_SBFE)) {
            return false;
          }
          auto UnwrapBfe32 = [&](IR::Ref R) -> IR::Ref {
            if (Header->Size == IR::OpSize::i32Bit && CurrentIR.GetOp<IR::IROp_Header>(R)->Op == IR::OP_BFE) {
              const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(R);
              if (B->Width == 32 && B->lsb == 0 && B->Src.IsPointer()) {
                return CurrentIR.GetNode(B->Src);
              }
            }
            return R;
          };
          const uint64_t ExpectedShift = (Header->Size == IR::OpSize::i32Bit) ? 31ULL : 63ULL;
          IR::Ref XRef = nullptr;
          if (SignH->Op == IR::OP_ASHR) {
            const auto* AshrOp = CurrentIR.GetOp<IR::IROp_Ashr>(SignRef);
            uint64_t ShiftAmt = 0;
            if (!AshrOp->Src1.IsPointer() || !TryGetConstValue(CurrentIR, AshrOp->Src2, ShiftAmt) ||
                ShiftAmt != ExpectedShift) {
              return false;
            }
            XRef = UnwrapBfe32(CurrentIR.GetNode(AshrOp->Src1));
          } else {
            const auto* SbfeOp = CurrentIR.GetOp<IR::IROp_Sbfe>(SignRef);
            if (SbfeOp->Width != 1 || SbfeOp->lsb != ExpectedShift || !SbfeOp->Src.IsPointer()) {
              return false;
            }
            XRef = UnwrapBfe32(CurrentIR.GetNode(SbfeOp->Src));
          }
          const auto* AddOp = CurrentIR.GetOp<IR::IROp_Add>(AddRef);
          if (!AddOp->Src1.IsPointer() || !AddOp->Src2.IsPointer()) {
            return false;
          }
          IR::Ref A1 = CurrentIR.GetNode(AddOp->Src1);
          IR::Ref A2 = CurrentIR.GetNode(AddOp->Src2);
          if (!((UnwrapBfe32(A1) == XRef && A2 == SignRef) || (UnwrapBfe32(A2) == XRef && A1 == SignRef))) {
            return false;
          }
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmAbs(Header->Size, XRef);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(AddRef);
          return true;
        };
        if (TryFuseAddSignAbs(XorOp->Src1, XorOp->Src2) || TryFuseAddSignAbs(XorOp->Src2, XorOp->Src1)) {
          continue;
        }
        auto TryFuseRotXor = [&](IR::OrderedNodeWrapper OtherWrap, IR::OrderedNodeWrapper RorWrap) -> bool {
          if (OtherWrap.IsInvalid() || !OtherWrap.IsPointer() || RorWrap.IsInvalid() || !RorWrap.IsPointer()) {
            return false;
          }
          IR::Ref RorRef = CurrentIR.GetNode(RorWrap);
          const auto* RorH = CurrentIR.GetOp<IR::IROp_Header>(RorRef);
          if (RorH->Op != IR::OP_ROR || RorH->Size != Header->Size || RorRef->GetUses() != 1) {
            return false;
          }
          const auto* RorOp = CurrentIR.GetOp<IR::IROp_Ror>(RorRef);
          uint64_t RotAmt = 0;
          if (!RorOp->Src1.IsPointer() || !TryGetConstValue(CurrentIR, RorOp->Src2, RotAmt)) {
            return false;
          }
          const uint64_t MaxRot = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
          if (RotAmt >= MaxRot) {
            return false;
          }
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmRotXor(
              Header->Size, CurrentIR.GetNode(OtherWrap), CurrentIR.GetNode(RorOp->Src1),
              static_cast<uint8_t>(RotAmt));
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(RorRef);
          return true;
        };
        if (TryFuseRotXor(XorOp->Src1, XorOp->Src2) || TryFuseRotXor(XorOp->Src2, XorOp->Src1)) {
          continue;
        }
      } else if (Header->Op == IR::OP_SUB) {
        const auto* SubOp = CurrentIR.GetOp<IR::IROp_Sub>(Node);
        if (SubOp->Src1.IsPointer() && SubOp->Src2.IsPointer()) {
          IR::Ref LeftRef = CurrentIR.GetNode(SubOp->Src1);
          IR::Ref SignRef = CurrentIR.GetNode(SubOp->Src2);
          const auto* LeftH = CurrentIR.GetOp<IR::IROp_Header>(LeftRef);
          const auto* SignH = CurrentIR.GetOp<IR::IROp_Header>(SignRef);
          if (LeftH->Op == IR::OP_XOR && LeftH->Size == Header->Size && LeftRef->GetUses() == 1 &&
              SignH->Size == Header->Size && (SignH->Op == IR::OP_ASHR || SignH->Op == IR::OP_SBFE)) {
            auto UnwrapBfe32 = [&](IR::Ref R) -> IR::Ref {
              if (Header->Size == IR::OpSize::i32Bit && CurrentIR.GetOp<IR::IROp_Header>(R)->Op == IR::OP_BFE) {
                const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(R);
                if (B->Width == 32 && B->lsb == 0 && B->Src.IsPointer()) {
                  return CurrentIR.GetNode(B->Src);
                }
              }
              return R;
            };
            const uint64_t ExpectedShift = (Header->Size == IR::OpSize::i32Bit) ? 31ULL : 63ULL;
            IR::Ref XRef = nullptr;
            if (SignH->Op == IR::OP_ASHR) {
              const auto* AshrOp = CurrentIR.GetOp<IR::IROp_Ashr>(SignRef);
              uint64_t ShiftAmt = 0;
              if (AshrOp->Src1.IsPointer() && TryGetConstValue(CurrentIR, AshrOp->Src2, ShiftAmt) &&
                  ShiftAmt == ExpectedShift) {
                XRef = UnwrapBfe32(CurrentIR.GetNode(AshrOp->Src1));
              }
            } else {
              const auto* SbfeOp = CurrentIR.GetOp<IR::IROp_Sbfe>(SignRef);
              if (SbfeOp->Width == 1 && SbfeOp->lsb == ExpectedShift && SbfeOp->Src.IsPointer()) {
                XRef = UnwrapBfe32(CurrentIR.GetNode(SbfeOp->Src));
              }
            }
            if (XRef != nullptr) {
              const auto* XorOp = CurrentIR.GetOp<IR::IROp_Xor>(LeftRef);
              if (XorOp->Src1.IsPointer() && XorOp->Src2.IsPointer()) {
                IR::Ref X1 = CurrentIR.GetNode(XorOp->Src1);
                IR::Ref X2 = CurrentIR.GetNode(XorOp->Src2);
                if ((UnwrapBfe32(X1) == XRef && X2 == SignRef) || (UnwrapBfe32(X2) == XRef && X1 == SignRef)) {
                  IREmit->SetWriteCursorBefore(Node);
                  auto Fused = IREmit->_WasmAbs(Header->Size, XRef);
                  IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
                  ToRemove.push_back(Node);
                  ToRemove.push_back(LeftRef);
                  continue;
                }
              }
            }
          }
          IR::Ref MulRef = LeftRef;
          MulRef = CurrentIR.GetNode(SubOp->Src2);
          const auto* MulH = CurrentIR.GetOp<IR::IROp_Header>(MulRef);
          if (MulH->Op == IR::OP_MUL && MulH->Size == Header->Size && MulRef->GetUses() == 1) {
            const auto* MulOp = CurrentIR.GetOp<IR::IROp_Mul>(MulRef);
            if (MulOp->Src1.IsPointer() && MulOp->Src2.IsPointer()) {
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmMAdd(
                  Header->Size, CurrentIR.GetNode(MulOp->Src1), CurrentIR.GetNode(MulOp->Src2),
                  CurrentIR.GetNode(SubOp->Src1), true);
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(MulRef);
              continue;
            }
          }
        }
      }

      if (Header->Op == IR::OP_OR &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) &&
          Header->Args[0].IsPointer() && Header->Args[1].IsPointer()) {
        const auto* OrOp = CurrentIR.GetOp<IR::IROp_Or>(Node);
        auto TryFuseOrBitSelect = [&](IR::OrderedNodeWrapper LeftWrap, IR::OrderedNodeWrapper RightWrap) -> bool {
          IR::Ref LeftRef = CurrentIR.GetNode(LeftWrap);
          IR::Ref RightRef = CurrentIR.GetNode(RightWrap);
          const auto* LeftH = CurrentIR.GetOp<IR::IROp_Header>(LeftRef);
          const auto* RightH = CurrentIR.GetOp<IR::IROp_Header>(RightRef);
          if (LeftH->Op != IR::OP_AND || LeftH->Size != Header->Size || LeftRef->GetUses() != 1 ||
              RightRef->GetUses() != 1 || RightH->Size != Header->Size) {
            return false;
          }
          const auto* AndOp = CurrentIR.GetOp<IR::IROp_And>(LeftRef);
          if (!AndOp->Src1.IsPointer() || !AndOp->Src2.IsPointer()) {
            return false;
          }
          if (RightH->Op == IR::OP_ANDN) {
            const auto* AndnOp = CurrentIR.GetOp<IR::IROp_Andn>(RightRef);
            if (!AndnOp->Src1.IsPointer() || !AndnOp->Src2.IsPointer()) {
              return false;
            }
            IR::Ref MaskRef = CurrentIR.GetNode(AndnOp->Src2);
            IR::Ref Src1Ref = nullptr;
            if (CurrentIR.GetNode(AndOp->Src2) == MaskRef) {
              Src1Ref = CurrentIR.GetNode(AndOp->Src1);
            } else if (CurrentIR.GetNode(AndOp->Src1) == MaskRef) {
              Src1Ref = CurrentIR.GetNode(AndOp->Src2);
            }
            if (Src1Ref != nullptr) {
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmBitSelect(
                  Header->Size, Src1Ref, CurrentIR.GetNode(AndnOp->Src1), MaskRef);
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(LeftRef);
              ToRemove.push_back(RightRef);
              return true;
            }
          } else if (RightH->Op == IR::OP_AND) {
            const auto* RightAndOp = CurrentIR.GetOp<IR::IROp_And>(RightRef);
            if (!RightAndOp->Src1.IsPointer() || !RightAndOp->Src2.IsPointer()) {
              return false;
            }
            auto MatchConstMask = [&](IR::OrderedNodeWrapper A1, IR::OrderedNodeWrapper A2,
                                      IR::OrderedNodeWrapper B1, IR::OrderedNodeWrapper B2) -> bool {
              IR::Ref C1Ref = CurrentIR.GetNode(A2);
              IR::Ref C2Ref = CurrentIR.GetNode(B2);
              const auto* C1H = CurrentIR.GetOp<IR::IROp_Header>(C1Ref);
              const auto* C2H = CurrentIR.GetOp<IR::IROp_Header>(C2Ref);
              if (C1H->Op != IR::OP_CONSTANT || C2H->Op != IR::OP_CONSTANT) {
                return false;
              }
              const uint64_t AllOnes = Header->Size == IR::OpSize::i32Bit ? 0xFFFFFFFFULL : ~0ULL;
              const uint64_t V1 = CurrentIR.GetOp<IR::IROp_Constant>(C1Ref)->Constant & AllOnes;
              const uint64_t V2 = CurrentIR.GetOp<IR::IROp_Constant>(C2Ref)->Constant & AllOnes;
              if ((V1 ^ V2) != AllOnes) {
                return false;
              }
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmBitSelect(
                  Header->Size, CurrentIR.GetNode(A1), CurrentIR.GetNode(B1), C1Ref);
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(LeftRef);
              ToRemove.push_back(RightRef);
              return true;
            };
            if (MatchConstMask(AndOp->Src1, AndOp->Src2, RightAndOp->Src1, RightAndOp->Src2) ||
                MatchConstMask(AndOp->Src1, AndOp->Src2, RightAndOp->Src2, RightAndOp->Src1) ||
                MatchConstMask(AndOp->Src2, AndOp->Src1, RightAndOp->Src1, RightAndOp->Src2) ||
                MatchConstMask(AndOp->Src2, AndOp->Src1, RightAndOp->Src2, RightAndOp->Src1)) {
              return true;
            }
            auto MatchNotMask = [&](IR::OrderedNodeWrapper A1, IR::OrderedNodeWrapper A2,
                                    IR::OrderedNodeWrapper B1, IR::OrderedNodeWrapper B2) -> bool {
              IR::Ref MaskRef = CurrentIR.GetNode(A2);
              IR::Ref NotRef = CurrentIR.GetNode(B2);
              const auto* NotH = CurrentIR.GetOp<IR::IROp_Header>(NotRef);
              if (NotH->Op != IR::OP_NOT || NotH->Size != Header->Size || NotRef->GetUses() != 1) {
                return false;
              }
              const auto* NotOp = CurrentIR.GetOp<IR::IROp_Not>(NotRef);
              if (!NotOp->Src.IsPointer() || CurrentIR.GetNode(NotOp->Src) != MaskRef) {
                return false;
              }
              IREmit->SetWriteCursorBefore(Node);
              auto Fused = IREmit->_WasmBitSelect(
                  Header->Size, CurrentIR.GetNode(A1), CurrentIR.GetNode(B1), MaskRef);
              IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
              ToRemove.push_back(Node);
              ToRemove.push_back(LeftRef);
              ToRemove.push_back(RightRef);
              ToRemove.push_back(NotRef);
              return true;
            };
            if (MatchNotMask(AndOp->Src1, AndOp->Src2, RightAndOp->Src1, RightAndOp->Src2) ||
                MatchNotMask(AndOp->Src1, AndOp->Src2, RightAndOp->Src2, RightAndOp->Src1) ||
                MatchNotMask(AndOp->Src2, AndOp->Src1, RightAndOp->Src1, RightAndOp->Src2) ||
                MatchNotMask(AndOp->Src2, AndOp->Src1, RightAndOp->Src2, RightAndOp->Src1)) {
              return true;
            }
          }
          return false;
        };
        if (TryFuseOrBitSelect(OrOp->Src1, OrOp->Src2) || TryFuseOrBitSelect(OrOp->Src2, OrOp->Src1)) {
          continue;
        }
      } else if (Header->Op == IR::OP_XOR &&
                 (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) &&
                 Header->Args[0].IsPointer() && Header->Args[1].IsPointer()) {
        const auto* XorOp = CurrentIR.GetOp<IR::IROp_Xor>(Node);
        auto TryFuseXorBitSelect = [&](IR::OrderedNodeWrapper Src2Wrap, IR::OrderedNodeWrapper AndWrap) -> bool {
          IR::Ref AndRef = CurrentIR.GetNode(AndWrap);
          const auto* AndH = CurrentIR.GetOp<IR::IROp_Header>(AndRef);
          if (AndH->Op != IR::OP_AND || AndH->Size != Header->Size || AndRef->GetUses() != 1) {
            return false;
          }
          const auto* AndOp = CurrentIR.GetOp<IR::IROp_And>(AndRef);
          if (!AndOp->Src1.IsPointer() || !AndOp->Src2.IsPointer()) {
            return false;
          }
          IR::Ref Src2Ref = CurrentIR.GetNode(Src2Wrap);
          auto MatchInnerXor = [&](IR::OrderedNodeWrapper InnerWrap, IR::OrderedNodeWrapper MaskWrap) -> bool {
            IR::Ref InnerRef = CurrentIR.GetNode(InnerWrap);
            const auto* InnerH = CurrentIR.GetOp<IR::IROp_Header>(InnerRef);
            if (InnerH->Op != IR::OP_XOR || InnerH->Size != Header->Size || InnerRef->GetUses() != 1) {
              return false;
            }
            const auto* InnerXor = CurrentIR.GetOp<IR::IROp_Xor>(InnerRef);
            if (!InnerXor->Src1.IsPointer() || !InnerXor->Src2.IsPointer()) {
              return false;
            }
            IR::Ref Src1Ref = nullptr;
            if (CurrentIR.GetNode(InnerXor->Src2) == Src2Ref) {
              Src1Ref = CurrentIR.GetNode(InnerXor->Src1);
            } else if (CurrentIR.GetNode(InnerXor->Src1) == Src2Ref) {
              Src1Ref = CurrentIR.GetNode(InnerXor->Src2);
            }
            if (Src1Ref == nullptr) {
              return false;
            }
            IREmit->SetWriteCursorBefore(Node);
            auto Fused = IREmit->_WasmBitSelect(
                Header->Size, Src1Ref, Src2Ref, CurrentIR.GetNode(MaskWrap));
            IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
            ToRemove.push_back(Node);
            ToRemove.push_back(AndRef);
            ToRemove.push_back(InnerRef);
            return true;
          };
          return MatchInnerXor(AndOp->Src1, AndOp->Src2) || MatchInnerXor(AndOp->Src2, AndOp->Src1);
        };
        if (TryFuseXorBitSelect(XorOp->Src1, XorOp->Src2) || TryFuseXorBitSelect(XorOp->Src2, XorOp->Src1)) {
          continue;
        }
      }

      if (Header->Op == IR::OP_SUB || Header->Op == IR::OP_AND ||
          Header->Op == IR::OP_OR || Header->Op == IR::OP_XOR) {
        const uint8_t AluOp = Header->Op == IR::OP_SUB ? 1 :
                              Header->Op == IR::OP_AND ? 2 :
                              Header->Op == IR::OP_OR  ? 3 : 4;
        auto TryFuseShiftALU = [&](IR::OrderedNodeWrapper OtherWrap, IR::OrderedNodeWrapper ShWrap) -> bool {
          if (OtherWrap.IsInvalid() || !OtherWrap.IsPointer() || ShWrap.IsInvalid() || !ShWrap.IsPointer()) {
            return false;
          }
          IR::Ref ShRef = CurrentIR.GetNode(ShWrap);
          const auto* ShH = CurrentIR.GetOp<IR::IROp_Header>(ShRef);
          if ((ShH->Op != IR::OP_LSHL && ShH->Op != IR::OP_LSHR && ShH->Op != IR::OP_ASHR) ||
              ShH->Size != Header->Size || ShRef->GetUses() != 1) {
            return false;
          }
          const uint8_t ShiftKind = ShH->Op == IR::OP_LSHL ? 0 : (ShH->Op == IR::OP_LSHR ? 1 : 2);
          IR::OrderedNodeWrapper ShSrc1 = ShH->Args[0];
          IR::OrderedNodeWrapper ShSrc2 = ShH->Args[1];
          uint64_t ShiftAmt = 0;
          if (ShSrc1.IsInvalid() || !ShSrc1.IsPointer() || !TryGetConstValue(CurrentIR, ShSrc2, ShiftAmt)) {
            return false;
          }
          const uint64_t MaxSh = (Header->Size == IR::OpSize::i32Bit ? 32 : 64);
          if (ShiftAmt == 0 || ShiftAmt >= MaxSh) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmShiftALU(
              Header->Size, CurrentIR.GetNode(OtherWrap), CurrentIR.GetNode(ShSrc1),
              ShiftKind, static_cast<uint8_t>(ShiftAmt), AluOp);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(ShRef);
          return true;
        };
        if (Header->Op == IR::OP_SUB) {
          if (TryFuseShiftALU(Header->Args[0], Header->Args[1])) continue;
        } else {
          if (TryFuseShiftALU(Header->Args[0], Header->Args[1]) || TryFuseShiftALU(Header->Args[1], Header->Args[0])) continue;
        }
      } else if (Header->Op == IR::OP_MUL) {
        auto TryFuseXorMul = [&](IR::OrderedNodeWrapper XorWrap, IR::OrderedNodeWrapper MulWrap) -> bool {
          if (XorWrap.IsInvalid() || !XorWrap.IsPointer() || MulWrap.IsInvalid() || !MulWrap.IsPointer()) {
            return false;
          }
          IR::Ref XorRef = CurrentIR.GetNode(XorWrap);
          const auto* XorH = CurrentIR.GetOp<IR::IROp_Header>(XorRef);
          if (XorH->Op != IR::OP_XOR || XorH->Size != Header->Size || XorRef->GetUses() != 1 ||
              !XorH->Args[0].IsPointer() || !XorH->Args[1].IsPointer()) {
            return false;
          }
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmXorMul(
              Header->Size, CurrentIR.GetNode(XorH->Args[0]), CurrentIR.GetNode(XorH->Args[1]),
              CurrentIR.GetNode(MulWrap));
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(XorRef);
          return true;
        };
        if (!TryFuseXorMul(Header->Args[0], Header->Args[1])) {
          TryFuseXorMul(Header->Args[1], Header->Args[0]);
        }
      }
      if (Header->Op == IR::OP_ADD || Header->Op == IR::OP_SUB ||
          Header->Op == IR::OP_XOR || Header->Op == IR::OP_OR) {
        bool UsedByMul = false;
        if (Header->Op == IR::OP_XOR && Node->GetUses() == 1) {
          for (size_t K = 0; K < BlockCount; ++K) {
            IR::Ref Cand = BlockPtr[K];
            const auto* CandH = CurrentIR.GetOp<IR::IROp_Header>(Cand);
            if (CandH->Op == IR::OP_MUL &&
                ((CandH->Args[0].IsPointer() && CurrentIR.GetNode(CandH->Args[0]) == Node) ||
                 (CandH->Args[1].IsPointer() && CurrentIR.GetNode(CandH->Args[1]) == Node))) {
              UsedByMul = true;
              break;
            }
          }
        }
        if (!UsedByMul) {
          auto TryFuseMaskALU = [&](IR::OrderedNodeWrapper AndWrap, IR::OrderedNodeWrapper OtherWrap) -> bool {
            if (AndWrap.IsInvalid() || !AndWrap.IsPointer() || OtherWrap.IsInvalid() || !OtherWrap.IsPointer()) {
              return false;
            }
            IR::Ref AndRef = CurrentIR.GetNode(AndWrap);
            const auto* AndH = CurrentIR.GetOp<IR::IROp_Header>(AndRef);
            if (AndH->Op != IR::OP_AND || AndH->Size != Header->Size || AndRef->GetUses() != 1) {
              return false;
            }
            uint64_t Mask = 0;
            IR::Ref BaseRef = nullptr;
            if (AndH->Args[0].IsPointer() && TryGetConstValue(CurrentIR, AndH->Args[1], Mask)) {
              BaseRef = CurrentIR.GetNode(AndH->Args[0]);
            } else if (AndH->Args[1].IsPointer() && TryGetConstValue(CurrentIR, AndH->Args[0], Mask)) {
              BaseRef = CurrentIR.GetNode(AndH->Args[1]);
            } else {
              return false;
            }
            const uint8_t ALUOp =
                (Header->Op == IR::OP_ADD) ? 0u : (Header->Op == IR::OP_SUB) ? 1u : (Header->Op == IR::OP_XOR) ? 2u : 3u;
            IREmit->SetWriteCursorBefore(Node);
            auto Fused = IREmit->_WasmMaskALU(Header->Size, BaseRef, CurrentIR.GetNode(OtherWrap), Mask, ALUOp);
            IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
            ToRemove.push_back(Node);
            ToRemove.push_back(AndRef);
            return true;
          };
          if (Header->Op == IR::OP_SUB) {
            TryFuseMaskALU(Header->Args[0], Header->Args[1]);
          } else if (!TryFuseMaskALU(Header->Args[0], Header->Args[1])) {
            TryFuseMaskALU(Header->Args[1], Header->Args[0]);
          }
        }
      }
      }
      if ((Header->Op == IR::OP_LOADMEM || Header->Op == IR::OP_LOADMEMTSO ||
           Header->Op == IR::OP_STOREMEM || Header->Op == IR::OP_STOREMEMTSO)) {
        const bool IsStore = (Header->Op == IR::OP_STOREMEM || Header->Op == IR::OP_STOREMEMTSO);
        const uint8_t AddrIdx = IsStore ? IR::IROp_StoreMem::Addr_Index : IR::IROp_LoadMem::Addr_Index;
        const uint8_t OffsetIdx = IsStore ? IR::IROp_StoreMem::Offset_Index : IR::IROp_LoadMem::Offset_Index;
        const IR::OrderedNodeWrapper AddrWrap = Header->Args[AddrIdx];
        const IR::OrderedNodeWrapper OffsetWrap = Header->Args[OffsetIdx];
        if (OffsetWrap.IsInvalid() && !AddrWrap.IsInvalid() && AddrWrap.IsPointer()) {
          IR::Ref AddRef = CurrentIR.GetNode(AddrWrap);
          const auto* AddH = CurrentIR.GetOp<IR::IROp_Header>(AddRef);
          if (AddH->Op == IR::OP_ADD && AddH->Size == IR::OpSize::i64Bit) {
            IR::Ref BaseRef = nullptr;
            IR::Ref ConstRef = nullptr;
            uint64_t Disp = 0;
            if (AddH->Args[0].IsPointer() && AddH->Args[1].IsPointer() &&
                TryGetConstValue(CurrentIR, AddH->Args[1], Disp) && Disp > 0 && Disp <= 0x7fffffffULL) {
              BaseRef = CurrentIR.GetNode(AddH->Args[0]);
              ConstRef = CurrentIR.GetNode(AddH->Args[1]);
            } else if (AddH->Args[1].IsPointer() && AddH->Args[0].IsPointer() &&
                       TryGetConstValue(CurrentIR, AddH->Args[0], Disp) && Disp > 0 && Disp <= 0x7fffffffULL) {
              BaseRef = CurrentIR.GetNode(AddH->Args[1]);
              ConstRef = CurrentIR.GetNode(AddH->Args[0]);
            }
            if (BaseRef && ConstRef) {
              IREmit->ReplaceNodeArgument(Node, AddrIdx, BaseRef);
              IREmit->ReplaceNodeArgument(Node, OffsetIdx, ConstRef);
              if (Header->Op == IR::OP_LOADMEM) {
                auto* M = CurrentIR.GetOp<IR::IROp_LoadMem>(Node);
                M->OffsetType = IR::MemOffsetType::SXTX;
                M->OffsetScale = 1;
              } else if (Header->Op == IR::OP_LOADMEMTSO) {
                auto* M = CurrentIR.GetOp<IR::IROp_LoadMemTSO>(Node);
                M->OffsetType = IR::MemOffsetType::SXTX;
                M->OffsetScale = 1;
              } else if (Header->Op == IR::OP_STOREMEM) {
                auto* M = CurrentIR.GetOp<IR::IROp_StoreMem>(Node);
                M->OffsetType = IR::MemOffsetType::SXTX;
                M->OffsetScale = 1;
              } else {
                auto* M = CurrentIR.GetOp<IR::IROp_StoreMemTSO>(Node);
                M->OffsetType = IR::MemOffsetType::SXTX;
                M->OffsetScale = 1;
              }
              if (AddRef->GetUses() == 0) {
                ToRemove.push_back(AddRef);
              }
            }
          }
        }
      }
      if ((Header->Op == IR::OP_VFADDSCALARINSERT || Header->Op == IR::OP_VFSUBSCALARINSERT) &&
                 Header->Size == IR::OpSize::i128Bit &&
                 (Header->ElementSize == IR::OpSize::i32Bit || Header->ElementSize == IR::OpSize::i64Bit)) {
        const bool IsSub = (Header->Op == IR::OP_VFSUBSCALARINSERT);
        IR::OrderedNodeWrapper Vec1Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_VFSubScalarInsert>(Node)->Vector1
            : CurrentIR.GetOp<IR::IROp_VFAddScalarInsert>(Node)->Vector1;
        IR::OrderedNodeWrapper Vec2Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_VFSubScalarInsert>(Node)->Vector2
            : CurrentIR.GetOp<IR::IROp_VFAddScalarInsert>(Node)->Vector2;
        auto TryFuseFloatMulAdd = [&](IR::OrderedNodeWrapper AccWrap, IR::OrderedNodeWrapper MulWrap) -> bool {
          if (AccWrap.IsInvalid() || !AccWrap.IsPointer() || MulWrap.IsInvalid() || !MulWrap.IsPointer()) {
            return false;
          }
          IR::Ref MulRef = CurrentIR.GetNode(MulWrap);
          const auto* MulH = CurrentIR.GetOp<IR::IROp_Header>(MulRef);
          if (MulH->Op != IR::OP_VFMULSCALARINSERT || MulH->Size != Header->Size ||
              MulH->ElementSize != Header->ElementSize || MulRef->GetUses() != 1) {
            return false;
          }
          const auto* MulOp = CurrentIR.GetOp<IR::IROp_VFMulScalarInsert>(MulRef);
          if (!MulOp->Vector1.IsPointer() || !MulOp->Vector2.IsPointer()) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmFloatMulAdd(
              Header->Size, Header->ElementSize,
              CurrentIR.GetNode(AccWrap), CurrentIR.GetNode(MulOp->Vector1), CurrentIR.GetNode(MulOp->Vector2),
              IsSub);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(MulRef);
          return true;
        };
        TryFuseFloatMulAdd(Vec1Wrap, Vec2Wrap);
      } else if ((Header->Op == IR::OP_VFADD || Header->Op == IR::OP_VFSUB) &&
                 (Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit) &&
                 (Header->ElementSize == IR::OpSize::i32Bit || Header->ElementSize == IR::OpSize::i64Bit)) {
        const bool IsSub = (Header->Op == IR::OP_VFSUB);
        IR::OrderedNodeWrapper Vec1Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_VFSub>(Node)->Vector1
            : CurrentIR.GetOp<IR::IROp_VFAdd>(Node)->Vector1;
        IR::OrderedNodeWrapper Vec2Wrap = IsSub
            ? CurrentIR.GetOp<IR::IROp_VFSub>(Node)->Vector2
            : CurrentIR.GetOp<IR::IROp_VFAdd>(Node)->Vector2;
        auto TryFuseVecFloatMulAdd = [&](IR::OrderedNodeWrapper AccWrap, IR::OrderedNodeWrapper MulWrap) -> bool {
          if (AccWrap.IsInvalid() || !AccWrap.IsPointer() || MulWrap.IsInvalid() || !MulWrap.IsPointer()) {
            return false;
          }
          IR::Ref MulRef = CurrentIR.GetNode(MulWrap);
          const auto* MulH = CurrentIR.GetOp<IR::IROp_Header>(MulRef);
          if (MulH->Op != IR::OP_VFMUL || MulH->Size != Header->Size ||
              MulH->ElementSize != Header->ElementSize || MulRef->GetUses() != 1) {
            return false;
          }
          const auto* MulOp = CurrentIR.GetOp<IR::IROp_VFMul>(MulRef);
          if (!MulOp->Vector1.IsPointer() || !MulOp->Vector2.IsPointer()) return false;
          IREmit->SetWriteCursorBefore(Node);
          auto Fused = IREmit->_WasmVectorFloatMulAdd(
              Header->Size, Header->ElementSize,
              CurrentIR.GetNode(AccWrap), CurrentIR.GetNode(MulOp->Vector1), CurrentIR.GetNode(MulOp->Vector2),
              IsSub);
          IREmit->ReplaceUsesWithAfter(Node, Fused.Node, Node);
          ToRemove.push_back(Node);
          ToRemove.push_back(MulRef);
          return true;
        };
        if (!TryFuseVecFloatMulAdd(Vec1Wrap, Vec2Wrap) && !IsSub) {
          TryFuseVecFloatMulAdd(Vec2Wrap, Vec1Wrap);
        }
      }
      if (ToRemove.size() != PrevToRem) {
        CurrentIR = IREmit->ViewIR();
      }
    }
  };
  if (UseCachedWalk3) {
    for (const auto& Range : Walk3Blocks) {
      RunWalk3Block(Walk3Nodes.data() + Range.Start, Range.Count);
    }
  } else if (!Walk3Nodes.empty()) {
    for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
      auto& BlkW3 = S.BlkW3;
      BlkW3.clear();
      for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
        if (static_cast<size_t>(Header->Op) < kAlgOpTableSize &&
            (kAlgOpFlags[static_cast<size_t>(Header->Op)] & kAlgWalk3) != 0u) {
          BlkW3.push_back(Node);
        }
      }
      if (!BlkW3.empty()) {
        RunWalk3Block(BlkW3.data(), BlkW3.size());
      }
    }
  }
  if (!ToRemove.empty()) {
    size_t RemOut = 0;
    for (IR::Ref Node : ToRemove) {
      if (Node->GetUses() == 0) {
        ToRemove[RemOut++] = Node;
      }
    }
    ToRemove.resize(RemOut);
    if (ToRemove.size() > 8u) {
      std::sort(ToRemove.begin(), ToRemove.end());
    }
    FilterRemoved(Walk4Nodes);
    FilterRemoved(DeadConstCands);
    for (IR::Ref Node : ToRemove) {
      IREmit->Remove(Node);
    }
  }
  } // if (RegionMask & RegHasWalk3)
  CurrentIR = IREmit->ViewIR();
  auto TryInlineConstArg = [&](IR::Ref TargetNode, uint8_t ArgIdx, IR::OrderedNodeWrapper Arg) {
    if (Arg.IsInvalid() || !Arg.IsPointer()) {
      return;
    }
    IR::Ref ConstRef = CurrentIR.GetNode(Arg);
    const auto* CH = CurrentIR.GetOp<IR::IROp_Header>(ConstRef);
    if (CH->Op != IR::OP_CONSTANT) {
      return;
    }
    uint64_t Val = CurrentIR.GetOp<IR::IROp_Constant>(ConstRef)->Constant;
    if (CH->Size == IR::OpSize::i32Bit) Val &= 0xFFFFFFFFULL;
    else if (CH->Size == IR::OpSize::i16Bit) Val &= 0xFFFFULL;
    else if (CH->Size == IR::OpSize::i8Bit) Val &= 0xFFULL;
    IREmit->SetWriteCursorBefore(TargetNode);
    auto Inline = IREmit->_InlineConstant(Val);
    IREmit->ReplaceNodeArgument(TargetNode, ArgIdx, Inline.Node);
    CurrentIR = IREmit->ViewIR();
  };
  auto InlineWalk4Node = [&](IR::Ref Node, const IR::IROp_Header* Header) {
    switch (Header->Op) {
    case IR::OP_ADD:
    case IR::OP_SUB:
    case IR::OP_AND:
    case IR::OP_OR:
    case IR::OP_XOR:
    case IR::OP_MUL:
    case IR::OP_SUBNZCV:
    case IR::OP_ADDNZCV:
      TryInlineConstArg(Node, 0, Header->Args[0]);
      TryInlineConstArg(Node, 1, Header->Args[1]);
      break;
    case IR::OP_LSHL:
    case IR::OP_LSHR:
    case IR::OP_ASHR:
    case IR::OP_ROR:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_ADDWITHFLAGS:
    case IR::OP_TESTNZ:
      TryInlineConstArg(Node, 1, Header->Args[1]);
      break;
    case IR::OP_CONDJUMP: {
      const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
      TryInlineConstArg(Node, 0, CJ->Cmp1);
      TryInlineConstArg(Node, 1, CJ->Cmp2);
      break;
    }
    case IR::OP_NZCVSELECT: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_NZCVSelect>(Node);
      TryInlineConstArg(Node, 0, Sel->TrueVal);
      TryInlineConstArg(Node, 1, Sel->FalseVal);
      break;
    }
    case IR::OP_NZCVSELECTINCREMENT: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_NZCVSelectIncrement>(Node);
      TryInlineConstArg(Node, 0, Sel->TrueVal);
      TryInlineConstArg(Node, 1, Sel->FalseVal);
      break;
    }
    case IR::OP_SELECT: {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(Node);
      TryInlineConstArg(Node, 1, Sel->Cmp2);
      TryInlineConstArg(Node, 2, Sel->TrueVal);
      TryInlineConstArg(Node, 3, Sel->FalseVal);
      break;
    }
    case IR::OP_COPY:
      TryInlineConstArg(Node, 0, CurrentIR.GetOp<IR::IROp_Copy>(Node)->Source);
      break;
    // Note: OP_STOREREGISTER is intentionally excluded because RegisterAllocationPass
    // (DecodeSRANode/IsTrivial/TryPostRAMerge) expects its Value operand to be an
    // RA-allocated register and coalesces constants into GPRFixed directly.
    case IR::OP_STORECONTEXT: {
      const auto* SC = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
      if (SC->Class == IR::RegClass::GPR) {
        TryInlineConstArg(Node, 0, SC->Value);
      }
      break;
    }
    case IR::OP_STOREMEM: {
      const auto* SM = CurrentIR.GetOp<IR::IROp_StoreMem>(Node);
      if (SM->Class == IR::RegClass::GPR) {
        TryInlineConstArg(Node, 0, SM->Value);
      }
      break;
    }
    case IR::OP_STOREMEMTSO: {
      const auto* SM = CurrentIR.GetOp<IR::IROp_StoreMemTSO>(Node);
      if (SM->Class == IR::RegClass::GPR) {
        TryInlineConstArg(Node, 0, SM->Value);
      }
      break;
    }
    case IR::OP_EXITFUNCTION:
      TryInlineConstArg(Node, 0, CurrentIR.GetOp<IR::IROp_ExitFunction>(Node)->NewRIP);
      break;
    default:
      break;
    }
  };
  if ((RegionMask & RegHasConst) && (NeedFullWalk4 || !Walk4Nodes.empty())) {
    if (NeedFullWalk4) {
      for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
        (void)BlockHeader;
        for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
          InlineWalk4Node(Node, Header);
        }
      }
    } else {
      for (IR::Ref Node : Walk4Nodes) {
        InlineWalk4Node(Node, CurrentIR.GetOp<IR::IROp_Header>(Node));
      }
    }
  } // if ((RegionMask & RegHasConst) && ...)
  if ((RegionMask & RegHasDeadConstCand) && !DeadConstCands.empty()) {
    for (IR::Ref Node : DeadConstCands) {
      if (Node->GetUses() == 0) {
        IREmit->Remove(Node);
      }
    }
  } // if ((RegionMask & RegHasDeadConstCand) && ...)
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
  std::array<CachedSlot, 64> ActiveStores;
  size_t ActiveCount = 0;
  struct LcNode {
    IR::Ref Node;
    IR::IROps Op;
    uint8_t Flags;
  };
  // Z2 W576: Combine LcScratch TLS guards into 1 struct.
  struct LcScratch {
    std::vector<LcNode> Nodes;
    std::vector<IR::Ref> ToRemove;
  };
  thread_local LcScratch LcS;
  auto& Nodes = LcS.Nodes;
  auto& ToRemove = LcS.ToRemove;
  if (!Nodes.empty()) Nodes.clear();
  if (!ToRemove.empty()) ToRemove.clear();

  auto InvalidateRange = [&](uint32_t Start, uint32_t Bytes) {
    // H2-w401: Widen interval bounds to uint64_t to prevent 32-bit wrap on ContextClear/StoreContext.
    const uint64_t S64 = Start;
    const uint64_t E64 = S64 + Bytes;
    size_t Out = 0;
    for (size_t I = 0; I < ActiveCount; ++I) {
      const uint64_t SlotStart = ActiveStores[I].Offset;
      const uint64_t SlotEnd = SlotStart + ActiveStores[I].Bytes;
      if (S64 < SlotEnd && E64 > SlotStart) {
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

  // Lazy unique-predecessor lookup (zero heap alloc / zero scan unless MatchThreeWay queries it).
  // Skips nodes already queued in ToRemove so results match pre-mutation CFG even after _CondJump rewrites.
  auto FindUniquePred = [&](IR::Ref Target) -> IR::Ref {
    auto IsQueuedForRemoval = [&](IR::Ref Op) -> bool {
      for (IR::Ref Dead : ToRemove) {
        if (Dead == Op) {
          return true;
        }
      }
      return false;
    };
    IR::Ref Unique = nullptr;
    auto RecordEdge = [&](IR::Ref Dest, IR::Ref Pred) -> bool {
      if (Dest != Target) {
        return true;
      }
      if (Unique != nullptr) {
        Unique = nullptr;
        return false; // Multiple incoming edges: not unique.
      }
      Unique = Pred;
      return true;
    };
    for (auto [BNode, BHeader] : CurrentIR.GetBlocks()) {
      (void)BHeader;
      for (auto [N, H] : CurrentIR.GetCode(BNode)) {
        if (H->Op == IR::OP_JUMP) {
          if (IsQueuedForRemoval(N)) continue;
          const auto* J = CurrentIR.GetOp<IR::IROp_Jump>(N);
          if (J->TargetBlock.IsPointer() && !RecordEdge(CurrentIR.GetNode(J->TargetBlock), BNode)) {
            return nullptr;
          }
        } else if (H->Op == IR::OP_CONDJUMP) {
          if (IsQueuedForRemoval(N)) continue;
          const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(N);
          if (CJ->TrueBlock.IsPointer() && !RecordEdge(CurrentIR.GetNode(CJ->TrueBlock), BNode)) {
            return nullptr;
          }
          if (CJ->FalseBlock.IsPointer() && !RecordEdge(CurrentIR.GetNode(CJ->FalseBlock), BNode)) {
            return nullptr;
          }
        }
      }
    }
    return Unique;
  };

  // Z2 W540: Single L1-hot OP_LAST+1 table replacing the 94-case switch in
  // NormalizeWasmLocalContextForwarding and filtering zero-effect nodes out of Nodes
  // before the inner loop (100% bit-identical to original switch & MatchThreeWay scan).
  static constexpr size_t kLcOpTableSize = static_cast<size_t>(IR::IROps::OP_LAST) + 1;
  constexpr uint8_t kLcClearPending = 1u << 0;
  constexpr uint8_t kLcResetActive  = 1u << 1;
  constexpr uint8_t kLcSpecial      = 1u << 2;
  static constexpr auto kLocalCtxOpFlags = []() constexpr {
    std::array<uint8_t, kLcOpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t Bits) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kLcOpTableSize) T[Idx] |= Bits;
    };
    for (IR::IROps Op : {
      IR::OP_ATOMICFETCHADD, IR::OP_ATOMICFETCHAND, IR::OP_ATOMICFETCHCLR, IR::OP_ATOMICFETCHNEG,
      IR::OP_ATOMICFETCHOR, IR::OP_ATOMICFETCHSUB, IR::OP_ATOMICFETCHXOR, IR::OP_ATOMICSWAP,
      IR::OP_CACHELINECLEAN, IR::OP_CACHELINECLEAR, IR::OP_CACHELINEZERO, IR::OP_CAS,
      IR::OP_CASPAIR, IR::OP_CYCLECOUNTER, IR::OP_DIV, IR::OP_LOADCONTEXTINDEXED,
      IR::OP_LOADCONTEXTPAIR, IR::OP_LOADMEM, IR::OP_LOADMEMPAIR, IR::OP_LOADMEMTSO,
      IR::OP_MEMCPY, IR::OP_MEMSET, IR::OP_POP, IR::OP_POPTWO,
      IR::OP_PROCESSORID, IR::OP_PUSH, IR::OP_PUSHTWO, IR::OP_RDRAND,
      IR::OP_RMWHANDLE, IR::OP_STOREMEM, IR::OP_STOREMEMPAIR, IR::OP_STOREMEMTSO,
      IR::OP_STORESTACKMEM, IR::OP_TELEMETRYSETVALUE, IR::OP_UDIV, IR::OP_VBROADCASTFROMMEM,
      IR::OP_VLOADNONTEMPORAL, IR::OP_VLOADTWOGPRS, IR::OP_VLOADVECTORELEMENT, IR::OP_VLOADVECTORGATHERMASKED,
      IR::OP_VLOADVECTORGATHERMASKEDQPS, IR::OP_VLOADVECTORMASKED, IR::OP_VSTORENONTEMPORAL, IR::OP_VSTORENONTEMPORALPAIR,
      IR::OP_VSTOREVECTORELEMENT, IR::OP_VSTOREVECTORMASKED, IR::OP_WASMCHECKALIGNMENT, IR::OP_WASMCHECKMXCSR,
      IR::OP_WASMCHECKX87PENDINGINVALID, IR::OP_WASMCHECKXSTATE, IR::OP_WASMGATHERBEGIN, IR::OP_WASMGATHEREND,
      IR::OP_WASMLOADMEM, IR::OP_WASMLOADMEMTSO, IR::OP_WASMLOADSEGMENTDESCRIPTOR, IR::OP_WASMLOADVECTORMASKED,
      IR::OP_WASMREPMEMCPY32, IR::OP_WASMREPMEMSET32, IR::OP_WASMVBROADCASTFROMMEM, IR::OP_WASMVLOADCONTEXTELEMENT,
      IR::OP_WASMVLOADNONTEMPORAL, IR::OP_WASMVLOADVECTORELEMENT, IR::OP_WASMVLOADVECTORGATHERMASKED, IR::OP_WASMVLOADVECTORGATHERMASKEDQPS,
      IR::OP_WASMX87EXAMINE, IR::OP_WASMX87INTEGERSTORE, IR::OP_WASMX87LOADNARROW, IR::OP_WASMX87WAIT,
      IR::OP_XGETBV,
    }) {
      Set(Op, kLcClearPending);
    }
    for (IR::IROps Op : {
      IR::OP_BREAK, IR::OP_CALLBACKRETURN, IR::OP_CPUID, IR::OP_EXITFUNCTION,
      IR::OP_JUMP, IR::OP_STORECONTEXTINDEXED, IR::OP_STORECONTEXTPAIR, IR::OP_SYSCALL,
      IR::OP_THUNK, IR::OP_WASMSYSCALL, IR::OP_WASMX87BINARYSTACK, IR::OP_WASMX87EXTRACT,
      IR::OP_WASMX87REMAINDER, IR::OP_WASMX87SQRT, IR::OP_WASMX87TRIG,
    }) {
      Set(Op, kLcResetActive);
    }
    for (IR::IROps Op : {
      IR::OP_STORECONTEXT, IR::OP_LOADCONTEXT, IR::OP_CONTEXTCLEAR, IR::OP_CONDJUMP,
      IR::OP_XOR, IR::OP_AND,
    }) {
      Set(Op, kLcSpecial);
    }
    return T;
  }();
  auto LocalCtxFlags = [](IR::IROps Op) noexcept -> uint8_t {
    const size_t Idx = static_cast<size_t>(Op);
    return (Idx < kLcOpTableSize) ? kLocalCtxOpFlags[Idx] : 0u;
  };

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    ActiveCount = 0;
    if (!Nodes.empty()) Nodes.clear();
    // Z2 W576: Track BlockHasSpecial and skip leading non-special ops before the
    // first kLcSpecial (ActiveCount is strictly 0 until OP_STORECONTEXT runs).
    bool BlockHasSpecial = false;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      const IR::IROps Op = Header->Op;
      const uint8_t LcF = LocalCtxFlags(Op);
      if (LcF != 0u) {
        if ((LcF & kLcSpecial) != 0u) {
          BlockHasSpecial = true;
          Nodes.push_back({Node, Op, LcF});
        } else if (BlockHasSpecial) {
          Nodes.push_back({Node, Op, LcF});
        }
      }
    }
    if (!BlockHasSpecial) {
      continue;
    }

    for (const LcNode& Entry : Nodes) {
      const uint8_t LcF = Entry.Flags;
      if ((LcF & kLcSpecial) == 0u) {
        if ((LcF & kLcClearPending) != 0u) {
          ClearPendingStores();
        } else if ((LcF & kLcResetActive) != 0u) {
          ActiveCount = 0;
        }
        continue;
      }
      const IR::Ref Node = Entry.Node;
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      switch (Entry.Op) {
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
            if (Slot.Offset == Load->Offset && Slot.Class == Load->Class) {
              if (Slot.Size == Header->Size) {
                IREmit->ReplaceUsesWithAfter(Node, Slot.Value, Node);
                CurrentIR = IREmit->ViewIR();
                ToRemove.push_back(Node);
                Forwarded = true;
                break;
              } else if (Load->Class == IR::RegClass::GPR &&
                         Slot.Size == IR::OpSize::i64Bit &&
                         Header->Size == IR::OpSize::i32Bit) {
                const auto* ValH = CurrentIR.GetOp<IR::IROp_Header>(Slot.Value);
                if (ValH->Op == IR::OP_BFE) {
                  const auto* Bfe = CurrentIR.GetOp<IR::IROp_Bfe>(Slot.Value);
                  if (Bfe->Width == 32 && Bfe->lsb == 0 && Bfe->Src.IsPointer()) {
                    IR::Ref Inner = CurrentIR.GetNode(Bfe->Src);
                    if (CurrentIR.GetOp<IR::IROp_Header>(Inner)->Size == IR::OpSize::i32Bit) {
                      IREmit->ReplaceUsesWithAfter(Node, Inner, Node);
                      CurrentIR = IREmit->ViewIR();
                      ToRemove.push_back(Node);
                      Forwarded = true;
                      break;
                    }
                  }
                }
              }
            }
          }
          if (!Forwarded) {
            const uint32_t Bytes = SizeBytes(Header->Size);
            // Z3-w310: Widen interval bounds to uint64_t (matching InvalidateRange H2-w401) to prevent 32-bit wrap.
            const uint64_t LoadStart64 = Load->Offset;
            const uint64_t LoadEnd64 = LoadStart64 + Bytes;
            for (size_t I = 0; I < ActiveCount; ++I) {
              const uint64_t SlotStart64 = ActiveStores[I].Offset;
              const uint64_t SlotEnd64 = SlotStart64 + ActiveStores[I].Bytes;
              if (LoadStart64 < SlotEnd64 && LoadEnd64 > SlotStart64) {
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
      case IR::OP_CONTEXTCLEAR: {
        // Z2-w322: VZEROUPPER/VZEROALL zero CpuState::avx_high directly. Forwarding an earlier
        // StoreContext of an AVX-high slot across the clear returned the stale YMM[255:128].
        const auto* Clear = CurrentIR.GetOp<IR::IROp_ContextClear>(Node);
        InvalidateRange(Clear->Offset, Clear->Size);
        break;
      }
      case IR::OP_CONDJUMP: {
        const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
        if (!CJ->FromNZCV && (CJ->CompareSize == IR::OpSize::i32Bit || CJ->CompareSize == IR::OpSize::i64Bit)) {
          auto UnwrapVal = [&](IR::OrderedNodeWrapper W) -> IR::Ref {
            IR::Ref R = W.IsPointer() ? CurrentIR.GetNode(W) : nullptr;
            for (int Depth = 0; R != nullptr && Depth < 3; ++Depth) {
              const auto* H = CurrentIR.GetOp<IR::IROp_Header>(R);
              if (H->Op == IR::OP_COPY) {
                const auto* Cp = CurrentIR.GetOp<IR::IROp_Copy>(R);
                R = Cp->Source.IsPointer() ? CurrentIR.GetNode(Cp->Source) : nullptr;
              } else if (CJ->CompareSize == IR::OpSize::i32Bit && H->Op == IR::OP_BFE) {
                const auto* Bfe = CurrentIR.GetOp<IR::IROp_Bfe>(R);
                if (Bfe->Width == 32 && Bfe->lsb == 0 && Bfe->Src.IsPointer()) {
                  R = CurrentIR.GetNode(Bfe->Src);
                } else {
                  break;
                }
              } else {
                break;
              }
            }
            return R;
          };
          auto IsConstZero = [&](IR::OrderedNodeWrapper W) -> bool {
            uint64_t Val = 0;
            return TryGetConstValue(CurrentIR, W, Val) && Val == 0;
          };
          auto MatchThreeWay = [&](IR::OrderedNodeWrapper W) -> IR::Ref {
            IR::Ref R = UnwrapVal(W);
            if (!R) return nullptr;
            const auto* H = CurrentIR.GetOp<IR::IROp_Header>(R);
            if (H->Op == IR::OP_WASMTHREEWAYCMP) return R;
            if (H->Op == IR::OP_LOADCONTEXT && !CurrentIR.GetOp<IR::IROp_CodeBlock>(BlockNode)->EntryPoint) {
              IR::Ref PredBlk = FindUniquePred(BlockNode);
              if (PredBlk != nullptr) {
                const auto* Load = CurrentIR.GetOp<IR::IROp_LoadContext>(R);
                const uint32_t LoadBytes = SizeBytes(H->Size);
                bool ClobberedInCurBlock = false;
                for (const LcNode& CNEntry : Nodes) {
                  if (CNEntry.Node == R) {
                    break;
                  }
                  if (CNEntry.Op == IR::OP_STORECONTEXT) {
                    const auto* CH = CurrentIR.GetOp<IR::IROp_Header>(CNEntry.Node);
                    const auto* CSt = CurrentIR.GetOp<IR::IROp_StoreContext>(CNEntry.Node);
                    const uint32_t CBytes = SizeBytes(CH->Size);
                    if (uint64_t(Load->Offset) < uint64_t(CSt->Offset) + CBytes && uint64_t(Load->Offset) + LoadBytes > uint64_t(CSt->Offset)) {
                      ClobberedInCurBlock = true;
                      break;
                    }
                  } else if (CNEntry.Op == IR::OP_STORECONTEXTINDEXED || CNEntry.Op == IR::OP_STORECONTEXTPAIR ||
                             CNEntry.Op == IR::OP_CONTEXTCLEAR || CNEntry.Op == IR::OP_SYSCALL ||
                             CNEntry.Op == IR::OP_WASMSYSCALL || CNEntry.Op == IR::OP_CPUID ||
                             CNEntry.Op == IR::OP_BREAK || CNEntry.Op == IR::OP_CALLBACKRETURN ||
                             CNEntry.Op == IR::OP_THUNK) {
                    ClobberedInCurBlock = true;
                    break;
                  }
                }
                if (!ClobberedInCurBlock && Load->Class == IR::RegClass::GPR && H->Size != IR::OpSize::i128Bit) {
                  IR::Ref FoundTW = nullptr;
                  for (auto [PN, PH] : CurrentIR.GetCode(PredBlk)) {
                    if (PH->Op == IR::OP_STORECONTEXT) {
                      const auto* St = CurrentIR.GetOp<IR::IROp_StoreContext>(PN);
                      const uint32_t StBytes = SizeBytes(PH->Size);
                      if (St->Class == IR::RegClass::GPR && St->Offset == Load->Offset && StBytes == LoadBytes) {
                        IR::Ref Inner = UnwrapVal(St->Value);
                        if (Inner && CurrentIR.GetOp<IR::IROp_Header>(Inner)->Op == IR::OP_WASMTHREEWAYCMP) {
                          FoundTW = Inner;
                        } else {
                          FoundTW = nullptr;
                        }
                      } else if (uint64_t(Load->Offset) < uint64_t(St->Offset) + StBytes && uint64_t(Load->Offset) + LoadBytes > uint64_t(St->Offset)) {
                        FoundTW = nullptr;
                      }
                    } else if (PH->Op == IR::OP_STORECONTEXTINDEXED || PH->Op == IR::OP_STORECONTEXTPAIR ||
                               PH->Op == IR::OP_CONTEXTCLEAR || PH->Op == IR::OP_SYSCALL ||
                               PH->Op == IR::OP_WASMSYSCALL || PH->Op == IR::OP_CPUID ||
                               PH->Op == IR::OP_BREAK || PH->Op == IR::OP_CALLBACKRETURN ||
                               PH->Op == IR::OP_THUNK) {
                      FoundTW = nullptr;
                    }
                  }
                  return FoundTW;
                }
              }
            }
            return nullptr;
          };
          IR::Ref ThreeWayRef = nullptr;
          IR::CondClass Cond = CJ->Cond;
          if (IsConstZero(CJ->Cmp2)) {
            ThreeWayRef = MatchThreeWay(CJ->Cmp1);
          } else if (IsConstZero(CJ->Cmp1)) {
            ThreeWayRef = MatchThreeWay(CJ->Cmp2);
            switch (Cond) {
            case IR::CondClass::SGT: Cond = IR::CondClass::SLT; break;
            case IR::CondClass::SGE: Cond = IR::CondClass::SLE; break;
            case IR::CondClass::SLT: Cond = IR::CondClass::SGT; break;
            case IR::CondClass::SLE: Cond = IR::CondClass::SGE; break;
            default: break;
            }
          }
          if (ThreeWayRef) {
            const auto* TW = CurrentIR.GetOp<IR::IROp_WasmThreeWayCmp>(ThreeWayRef);
            const bool Signed = TW->Signed != 0;
            std::optional<IR::CondClass> Mapped;
            switch (Cond) {
            case IR::CondClass::EQ: Mapped = IR::CondClass::EQ; break;
            case IR::CondClass::NEQ: Mapped = IR::CondClass::NEQ; break;
            case IR::CondClass::SGT: Mapped = Signed ? IR::CondClass::SGT : IR::CondClass::UGT; break;
            case IR::CondClass::SGE: Mapped = Signed ? IR::CondClass::SGE : IR::CondClass::UGE; break;
            case IR::CondClass::SLT: Mapped = Signed ? IR::CondClass::SLT : IR::CondClass::ULT; break;
            case IR::CondClass::SLE: Mapped = Signed ? IR::CondClass::SLE : IR::CondClass::ULE; break;
            default: break;
            }
            if (Mapped && TW->Src1.IsPointer() && TW->Src2.IsPointer()) {
              IREmit->SetWriteCursorBefore(Node);
              IREmit->_CondJump(
                  CurrentIR.GetNode(TW->Src1), CurrentIR.GetNode(TW->Src2),
                  CurrentIR.GetNode(CJ->TrueBlock), CurrentIR.GetNode(CJ->FalseBlock),
                  *Mapped, TW->CompareSize, false);
              CurrentIR = IREmit->ViewIR();
              ToRemove.push_back(Node);
              if (ThreeWayRef->GetUses() == 0) {
                ToRemove.push_back(ThreeWayRef);
              }
            }
          }
        }
        ActiveCount = 0;
        break;
      }
      case IR::OP_XOR:
      case IR::OP_AND: {
        // Fuse single-use constant shift feeding Xor/And into XorShift/AndShift
        // so x86_64 xorshift/hash loops avoid intermediate local.set/local.get pairs.
        if (Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit) {
          break;
        }
        const uint32_t Width = Header->Size == IR::OpSize::i32Bit ? 32u : 64u;
        const bool IsXor = Header->Op == IR::OP_XOR;
        IR::OrderedNodeWrapper Src1 = IsXor ? CurrentIR.GetOp<IR::IROp_Xor>(Node)->Src1 : CurrentIR.GetOp<IR::IROp_And>(Node)->Src1;
        IR::OrderedNodeWrapper Src2 = IsXor ? CurrentIR.GetOp<IR::IROp_Xor>(Node)->Src2 : CurrentIR.GetOp<IR::IROp_And>(Node)->Src2;
        auto TryMatchShift = [&](IR::OrderedNodeWrapper ShiftWrap, IR::Ref& ShiftRef, IR::Ref& ShiftBase,
                                 IR::ShiftType& ShiftKind, uint8_t& ShiftAmt) -> bool {
          if (ShiftWrap.IsInvalid() || ShiftWrap.IsImmediate() || !ShiftWrap.IsPointer()) {
            return false;
          }
          IR::Ref SNode = CurrentIR.GetNode(ShiftWrap);
          if (!SNode || SNode->GetUses() != 1) {
            return false;
          }
          const auto* SH = CurrentIR.GetOp<IR::IROp_Header>(SNode);
          if (SH->Size != Header->Size) {
            return false;
          }
          IR::OrderedNodeWrapper B, AmtW;
          if (SH->Op == IR::IROps::OP_LSHL) {
            const auto* S = CurrentIR.GetOp<IR::IROp_Lshl>(SNode);
            ShiftKind = IR::ShiftType::LSL;
            B = S->Src1;
            AmtW = S->Src2;
          } else if (SH->Op == IR::IROps::OP_LSHR) {
            const auto* S = CurrentIR.GetOp<IR::IROp_Lshr>(SNode);
            ShiftKind = IR::ShiftType::LSR;
            B = S->Src1;
            AmtW = S->Src2;
          } else if (SH->Op == IR::IROps::OP_ASHR) {
            const auto* S = CurrentIR.GetOp<IR::IROp_Ashr>(SNode);
            ShiftKind = IR::ShiftType::ASR;
            B = S->Src1;
            AmtW = S->Src2;
          } else {
            return false;
          }
          uint64_t C = 0;
          if (!TryGetConstValue(CurrentIR, AmtW, C) || C == 0 || C >= Width || !B.IsPointer()) {
            return false;
          }
          ShiftRef = SNode;
          ShiftBase = CurrentIR.GetNode(B);
          ShiftAmt = static_cast<uint8_t>(C);
          return ShiftBase != nullptr;
        };
        IR::Ref ShiftRef = nullptr;
        IR::Ref ShiftBase = nullptr;
        IR::Ref OtherRef = nullptr;
        IR::ShiftType ShiftKind = IR::ShiftType::LSL;
        uint8_t ShiftAmt = 0;
        if (Src1.IsPointer() && TryMatchShift(Src2, ShiftRef, ShiftBase, ShiftKind, ShiftAmt)) {
          OtherRef = CurrentIR.GetNode(Src1);
        } else if (Src2.IsPointer() && TryMatchShift(Src1, ShiftRef, ShiftBase, ShiftKind, ShiftAmt)) {
          OtherRef = CurrentIR.GetNode(Src2);
        }
        if (ShiftRef && OtherRef) {
          IREmit->SetWriteCursorBefore(Node);
          IR::Ref Fused = IsXor
            ? IREmit->_XorShift(Header->Size, OtherRef, ShiftBase, ShiftKind, ShiftAmt).Node
            : IREmit->_AndShift(Header->Size, OtherRef, ShiftBase, ShiftKind, ShiftAmt).Node;
          IREmit->ReplaceUsesWithAfter(Node, Fused, Node);
          CurrentIR = IREmit->ViewIR();
          ToRemove.push_back(Node);
          ToRemove.push_back(ShiftRef);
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
}
} // namespace FEXCore::CPU::Wasm64
