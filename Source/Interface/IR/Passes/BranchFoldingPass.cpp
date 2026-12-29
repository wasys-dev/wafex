// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "BranchFoldHelpers.h"
#include "Interface/IR/IREmitter.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <cstddef>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FEXCore::CPU::Wasm64 {
namespace {
static_assert(sizeof(IR::IROp_Add) == sizeof(IR::IROp_AddWithFlags));
static_assert(offsetof(IR::IROp_Add, Src1) == offsetof(IR::IROp_AddWithFlags, Src1));
static_assert(offsetof(IR::IROp_Add, Src2) == offsetof(IR::IROp_AddWithFlags, Src2));
static_assert(sizeof(IR::IROp_Sub) == sizeof(IR::IROp_SubWithFlags));
static_assert(offsetof(IR::IROp_Sub, Src1) == offsetof(IR::IROp_SubWithFlags, Src1));
static_assert(offsetof(IR::IROp_Sub, Src2) == offsetof(IR::IROp_SubWithFlags, Src2));

bool IsIntegerCompareCondition(IR::CondClass Cond) {
  switch (Cond) {
  case IR::CondClass::EQ:
  case IR::CondClass::NEQ:
  case IR::CondClass::UGE:
  case IR::CondClass::ULT:
  case IR::CondClass::UGT:
  case IR::CondClass::ULE:
  case IR::CondClass::SGE:
  case IR::CondClass::SLT:
  case IR::CondClass::SGT:
  case IR::CondClass::SLE:
    return true;
  default:
    return false;
  }
}

bool IsFlagNeutralGap(const IR::IRListView& CurrentIR, IR::Ref Node) {
  const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
  switch (Header->Op) {
  case IR::OP_STOREREGISTER:
  case IR::OP_STOREPF:
  case IR::OP_STOREAF:
  // GuestOpcode is a retained metadata marker and emits no guest operation.
  case IR::OP_GUESTOPCODE:
  case IR::OP_COPY:
  case IR::OP_CONSTANT:
  case IR::OP_INLINECONSTANT:
  case IR::OP_LOADREGISTER:
  case IR::OP_LOADCONTEXT:
  case IR::OP_ADD:
  case IR::OP_SUB:
  case IR::OP_AND:
  case IR::OP_OR:
  case IR::OP_XOR:
  case IR::OP_ANDN:
  case IR::OP_LSHL:
  case IR::OP_LSHR:
  case IR::OP_ASHR:
  case IR::OP_ROR:
  case IR::OP_NOT:
  case IR::OP_BFE:
  case IR::OP_SBFE:
  case IR::OP_BFI:
  case IR::OP_ADDSHIFT:
  case IR::OP_SUBSHIFT:
  case IR::OP_MUL:
  case IR::OP_WASMMADD:
  case IR::OP_WASMADDRSCALEADD:
  case IR::OP_WASMBITFIELDANDSHIFT:
  case IR::OP_WASMROTXOR:
  case IR::OP_WASMXORMUL:
  case IR::OP_WASMMASKALU:
  case IR::OP_WASMSHIFTALU:
  case IR::OP_WASMBITSELECT:
  case IR::OP_WASMEXTENDALU:
  case IR::OP_WASMMINMAX:
  case IR::OP_WASMABS:
  case IR::OP_WASMTHREEWAYCMP:
  case IR::OP_WASMFLOATMULADD:
  case IR::OP_WASMVECTORFLOATMULADD:
    return true;
  case IR::OP_LOADMEM:
  case IR::OP_STOREMEM:
    // Faulting guest memory accesses must keep preceding NZCV live for
    // exact pre-fault signal-frame EFLAGS.
    return false;
  case IR::OP_NEG:
    return CurrentIR.GetOp<IR::IROp_Neg>(Node)->Cond == IR::CondClass::AL;
  case IR::OP_STORECONTEXT: {
    const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
    // Z3-w311: Use uint64_t interval overlap (matching exact store width) so
    // wide stores and offsets near UINT32_MAX cannot bypass flags/pf_raw/af_raw.
    const uint64_t S64 = Store->Offset;
    const uint64_t StoreBytes = std::max<uint64_t>(1u, IR::OpSizeAsBits(Header->Size) / 8u);
    const uint64_t E64 = S64 + StoreBytes;
    const uint64_t FlagsStart = offsetof(FEXCore::Core::CPUState, flags[0]);
    const uint64_t FlagsEnd = FlagsStart + sizeof(FEXCore::Core::CPUState::flags);
    const uint64_t PfStart = offsetof(FEXCore::Core::CPUState, pf_raw);
    const uint64_t PfEnd = PfStart + sizeof(FEXCore::Core::CPUState::pf_raw);
    const uint64_t AfStart = offsetof(FEXCore::Core::CPUState, af_raw);
    const uint64_t AfEnd = AfStart + sizeof(FEXCore::Core::CPUState::af_raw);
    const bool HitFlags = S64 < FlagsEnd && E64 > FlagsStart;
    const bool HitPf = S64 < PfEnd && E64 > PfStart;
    const bool HitAf = S64 < AfEnd && E64 > AfStart;
    return !HitFlags && !HitPf && !HitAf;
  }
  default:
    return false;
  }
}

bool IsZeroTestBranchCondition(IR::CondClass Cond) {
  return Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ;
}

bool IsSignTestBranchCondition(IR::CondClass Cond) {
  return Cond == IR::CondClass::MI || Cond == IR::CondClass::PL;
}

bool IsSignedOrderingBranchCondition(IR::CondClass Cond) {
  return Cond == IR::CondClass::SLT || Cond == IR::CondClass::SGE || Cond == IR::CondClass::SGT || Cond == IR::CondClass::SLE;
}

bool IsSMCCompareBranchCondition(IR::CondClass Cond) {
  return IsZeroTestBranchCondition(Cond) || IsSignTestBranchCondition(Cond) || IsSignedOrderingBranchCondition(Cond);
}

bool FoldTestBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                    IR::Ref CodeNode, IR::Ref TestNode) {
  const bool IsSignTest = IsSignTestBranchCondition(Op->Cond);
  if (!IsSignTest && !IsZeroTestBranchCondition(Op->Cond)) {
    return false;
  }

  const auto* TestHeader = CurrentIR.GetOp<IR::IROp_Header>(TestNode);
  uint32_t TestWidth;
  IR::OpSize CompareSize;
  switch (TestHeader->Size) {
  case IR::OpSize::i8Bit:
    TestWidth = 8;
    CompareSize = IR::OpSize::i32Bit;
    break;
  case IR::OpSize::i16Bit:
    TestWidth = 16;
    CompareSize = IR::OpSize::i32Bit;
    break;
  case IR::OpSize::i32Bit:
    TestWidth = 32;
    CompareSize = IR::OpSize::i32Bit;
    break;
  case IR::OpSize::i64Bit:
    TestWidth = 64;
    CompareSize = IR::OpSize::i64Bit;
    break;
  default: return false;
  }

  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  if (TestHeader->Op == IR::OP_TESTNZ) {
    const auto* Test = CurrentIR.GetOp<IR::IROp_TestNZ>(TestNode);
    Src1 = Test->Src1;
    Src2 = Test->Src2;
  } else {
    const auto* Test = CurrentIR.GetOp<IR::IROp_TestZ>(TestNode);
    Src1 = Test->Src1;
    Src2 = Test->Src2;
  }

  // This pass runs before RA and must preserve SSA identity. Refuse post-RA
  // immediate/kill-marked operands instead of inferring equality from regs.
  if (Src1.IsInvalid() || Src2.IsInvalid() || !Src1.IsPointer() || !Src2.IsPointer()) {
    return false;
  }
  IR::Ref Src1Node = CurrentIR.GetNode(Src1);
  IR::Ref Src2Node = CurrentIR.GetNode(Src2);
  const bool SameSSAValue = Src1Node == Src2Node;

  const auto SavedWriteCursor = IREmit->GetWriteCursor();
  IREmit->SetWriteCursorBefore(TestNode);

  IR::Ref TestResult = Src1Node;
  if (!SameSSAValue) {
    TestResult = IREmit->_And(CompareSize, Src1Node, Src2Node);
  }
  // A bit test can use the original sign bit directly even when the
  // comparison register is wider. The zero test still masks the upper bits.
  if (!IsSignTest && TestWidth < 32) {
    const uint64_t WidthMask = (uint64_t {1} << TestWidth) - 1;
    const IR::Ref Mask = IREmit->_InlineConstant(static_cast<int64_t>(WidthMask));
    TestResult = IREmit->_And(CompareSize, TestResult, Mask);
  }
  const IR::Ref CompareValue = IREmit->_InlineConstant(IsSignTest ? TestWidth - 1 : 0);

  IREmit->SetWriteCursor(SavedWriteCursor);
  IREmit->ReplaceNodeArgument(CodeNode, 0, TestResult);
  IREmit->ReplaceNodeArgument(CodeNode, 1, CompareValue);
  Op->FromNZCV = false;
  Op->CompareSize = CompareSize;
  if (IsSignTest) {
    Op->Cond = Op->Cond == IR::CondClass::MI ? IR::CondClass::TSTNZ : IR::CondClass::TSTZ;
  }

  // Preserve a producer with SSA uses. Normally TestNZ/TestZ have no result,
  // but keep malformed or extended IR safe in the same way as other DCE paths.
  if (TestNode->GetUses() == 0) {
    if (SavedWriteCursor == TestNode) {
      IREmit->SetWriteCursor(CompareValue);
    }
    IREmit->Remove(TestNode);
  }
  return true;
}

bool FoldAddZeroBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                       IR::Ref CodeNode, IR::Ref AddNode) {
  if (!IsZeroTestBranchCondition(Op->Cond)) {
    return false;
  }

  const auto* AddHeader = CurrentIR.GetOp<IR::IROp_Header>(AddNode);
  if (AddHeader->Size != IR::OpSize::i32Bit && AddHeader->Size != IR::OpSize::i64Bit) {
    return false;
  }

  // AddNZCV has no SSA result. Refuse to unlink a malformed or extended IR op
  // if it has acquired a value use; its flag side effect is dead by contract.
  if (AddNode->GetUses() != 0) {
    return false;
  }

  const auto* Add = CurrentIR.GetOp<IR::IROp_AddNZCV>(AddNode);
  if (Add->Src1.IsInvalid() || Add->Src2.IsInvalid() || !Add->Src1.IsPointer() || !Add->Src2.IsPointer()) {
    return false;
  }
  const auto SavedWriteCursor = IREmit->GetWriteCursor();
  IREmit->SetWriteCursorBefore(AddNode);

  // Keep the result at the original integer width. In particular, i32 Add
  // truncation must happen before the zero comparison.
  const IR::Ref Sum = IREmit->_Add(AddHeader->Size, CurrentIR.GetNode(Add->Src1), CurrentIR.GetNode(Add->Src2));
  const IR::Ref Zero = IREmit->_InlineConstant(0);

  IREmit->SetWriteCursor(SavedWriteCursor);
  IREmit->ReplaceNodeArgument(CodeNode, 0, Sum);
  IREmit->ReplaceNodeArgument(CodeNode, 1, Zero);
  Op->FromNZCV = false;
  Op->CompareSize = AddHeader->Size;

  if (AddNode->GetUses() == 0) {
    if (SavedWriteCursor == AddNode) {
      IREmit->SetWriteCursor(Zero);
    }
    IREmit->Remove(AddNode);
  }
  return true;
}

bool FoldAddWithFlagsZeroBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                                IR::Ref CodeNode, IR::Ref AddNode) {
  if (!IsZeroTestBranchCondition(Op->Cond)) {
    return false;
  }

  auto* AddHeader = CurrentIR.GetOp<IR::IROp_Header>(AddNode);
  if (AddHeader->Size != IR::OpSize::i32Bit && AddHeader->Size != IR::OpSize::i64Bit) {
    return false;
  }

  // Keep the live SSA result used by StoreRegister and compare that exact
  // value. The outer FlagsOut check guarantees no later NZCV consumer, while
  // the caller's flag-neutral gap check excludes an intervening NZCV reader.
  const auto SavedWriteCursor = IREmit->GetWriteCursor();
  IREmit->SetWriteCursorBefore(AddNode);
  const IR::Ref Zero = IREmit->_InlineConstant(0);
  IREmit->SetWriteCursor(SavedWriteCursor);

  IREmit->ReplaceNodeArgument(CodeNode, 0, AddNode);
  IREmit->ReplaceNodeArgument(CodeNode, 1, Zero);
  Op->FromNZCV = false;
  Op->CompareSize = AddHeader->Size;

  // IROp_Add and IROp_AddWithFlags have the same checked layout above, so the
  // producer can keep its SSA identity while dropping its now-dead NZCV write.
  AddHeader->Op = IR::OP_ADD;
  return true;
}

bool FoldSubWithFlagsBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                            IR::Ref CodeNode, IR::Ref SubNode) {
  const bool SignTest = IsSignTestBranchCondition(Op->Cond);
  const bool ZeroTest = IsZeroTestBranchCondition(Op->Cond);
  const bool IntCmp = IsIntegerCompareCondition(Op->Cond);
  if (!SignTest && !ZeroTest && !IntCmp) {
    return false;
  }

  auto* SubHeader = CurrentIR.GetOp<IR::IROp_Header>(SubNode);
  if (SubHeader->Size != IR::OpSize::i32Bit && SubHeader->Size != IR::OpSize::i64Bit) {
    return false;
  }

  if (!SignTest && !ZeroTest) {
    const auto* Sub = CurrentIR.GetOp<IR::IROp_SubWithFlags>(SubNode);
    if (Sub->Src1.IsInvalid() || Sub->Src2.IsInvalid() || !Sub->Src1.IsPointer() || !Sub->Src2.IsPointer()) {
      return false;
    }
    IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(Sub->Src1));
    IREmit->ReplaceNodeArgument(CodeNode, 1, CurrentIR.GetNode(Sub->Src2));
    Op->FromNZCV = false;
    Op->CompareSize = SubHeader->Size;
    SubHeader->Op = IR::OP_SUB;
    return true;
  }

  // Keep every use of the exact truncated subtraction result.
  const auto SavedWriteCursor = IREmit->GetWriteCursor();
  IREmit->SetWriteCursorBefore(SubNode);
  const IR::Ref TestOperand = IREmit->_InlineConstant(SignTest ? IR::OpSizeAsBits(SubHeader->Size) - 1 : 0);
  IREmit->SetWriteCursor(SavedWriteCursor);

  IREmit->ReplaceNodeArgument(CodeNode, 0, SubNode);
  IREmit->ReplaceNodeArgument(CodeNode, 1, TestOperand);
  Op->FromNZCV = false;
  Op->CompareSize = SubHeader->Size;
  if (SignTest) {
    Op->Cond = Op->Cond == IR::CondClass::MI ? IR::CondClass::TSTNZ : IR::CondClass::TSTZ;
  }

  // The size and SSA fields are statically checked above. Preserve the result
  // node's identity and every existing use while dropping only dead flags.
  SubHeader->Op = IR::OP_SUB;
  return true;
}

bool IsConstantNode(IR::IRListView &CurrentIR, IR::Ref Node, int64_t Value) {
  if (Node == nullptr) {
    return false;
  }
  const auto *Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
  if (Header->Op == IR::OP_CONSTANT) {
    return CurrentIR.GetOp<IR::IROp_Constant>(Node)->Constant == Value;
  }
  if (Header->Op == IR::OP_INLINECONSTANT) {
    return CurrentIR.GetOp<IR::IROp_InlineConstant>(Node)->Constant == Value;
  }
  return false;
}

bool IsNode(IR::IRListView &CurrentIR, IR::OrderedNodeWrapper Value,
            IR::Ref Expected) {
  return !Value.IsInvalid() && Value.IsPointer() && CurrentIR.GetNode(Value) == Expected;
}

bool IsZeroNode(IR::IRListView &CurrentIR, IR::OrderedNodeWrapper Value) {
  return !Value.IsInvalid() && Value.IsPointer() &&
         IsConstantNode(CurrentIR, CurrentIR.GetNode(Value), 0);
}

struct CarryNormalization {
  IR::Ref Store;
  IR::Ref Xor;
  IR::Ref Constant;
  IR::Ref Load;
};

IR::Ref PreviousNode(IR::IRListView& CurrentIR, IR::Ref Node) {
  return Node == nullptr || Node->Header.Previous.IsInvalid() ? nullptr : CurrentIR.GetNode(Node->Header.Previous);
}

CarryNormalization MatchCarryNormalization(IR::IRListView& CurrentIR, IR::Ref Store) {
  const auto Xor = PreviousNode(CurrentIR, Store);
  const auto Constant = PreviousNode(CurrentIR, Xor);
  const auto Load = PreviousNode(CurrentIR, Constant);
  if (!Load || Load->GetUses() != 1 || Xor->GetUses() != 1 || Store->GetUses() != 0) {
    return {};
  }
  const auto* StoreHeader = CurrentIR.GetOp<IR::IROp_Header>(Store);
  const auto* XorHeader = CurrentIR.GetOp<IR::IROp_Header>(Xor);
  const auto* LoadHeader = CurrentIR.GetOp<IR::IROp_Header>(Load);
  if (StoreHeader->Size != IR::OpSize::i32Bit || XorHeader->Size != IR::OpSize::i32Bit ||
      LoadHeader->Size != IR::OpSize::i32Bit || XorHeader->Op != IR::OP_XOR || LoadHeader->Op != IR::OP_LOADNZCV ||
      !IsConstantNode(CurrentIR, Constant, 0x20000000)) {
    return {};
  }
  const auto* StoreOp = CurrentIR.GetOp<IR::IROp_StoreNZCV>(Store);
  const auto* XorOp = CurrentIR.GetOp<IR::IROp_Xor>(Xor);
  if (!IsNode(CurrentIR, StoreOp->Value, Xor) ||
      !((IsNode(CurrentIR, XorOp->Src1, Load) && IsNode(CurrentIR, XorOp->Src2, Constant)) ||
        (IsNode(CurrentIR, XorOp->Src2, Load) && IsNode(CurrentIR, XorOp->Src1, Constant)))) {
    return {};
  }
  return {Store, Xor, Constant, Load};
}

bool GetBlockExit(IR::IRListView &CurrentIR, IR::Ref BlockNode,
                  IR::Ref &ExitNode, IR::IROp_Header *&ExitHeader) {
  if (BlockNode == nullptr) {
    return false;
  }
  const auto *Block = CurrentIR.GetOp<IR::IROp_CodeBlock>(BlockNode);
  if (Block->Last.IsInvalid()) {
    return false;
  }
  auto CodeLast = CurrentIR.at(Block->Last);
  --CodeLast;
  auto [Node, Header] = CodeLast();
  ExitNode = Node;
  ExitHeader = Header;
  return Header->Op == IR::OP_CONDJUMP || Header->Op == IR::OP_JUMP;
}

struct SMCIncomingIndex {
  struct Incoming {
    uint8_t Count = 0; // Saturated: zero, one, or multiple explicit edges.
    IR::Ref FalseSource = nullptr;
  };
  IR::Ref FirstBlock = nullptr;
  std::unordered_map<IR::Ref, Incoming> Edges;

  explicit SMCIncomingIndex(IR::IRListView &CurrentIR) {
    const auto Add = [&](IR::OrderedNodeWrapper Target, IR::Ref Source, bool FalseEdge) {
      if (Target.IsInvalid()) return;
      auto &Edge = Edges[CurrentIR.GetNode(Target)];
      if (Edge.Count == 0) {
        Edge.Count = 1;
        Edge.FalseSource = FalseEdge ? Source : nullptr;
      } else {
        Edge.Count = 2;
        Edge.FalseSource = nullptr;
      }
    };
    for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
      (void)BlockHeader;
      if (!FirstBlock) FirstBlock = BlockNode;
      IR::Ref ExitNode = nullptr;
      IR::IROp_Header *ExitHeader = nullptr;
      if (!GetBlockExit(CurrentIR, BlockNode, ExitNode, ExitHeader)) continue;
      if (ExitHeader->Op == IR::OP_CONDJUMP) {
        const auto *Exit = CurrentIR.GetOp<IR::IROp_CondJump>(ExitNode);
        // Equal true/false targets still contribute two separate edges.
        Add(Exit->TrueBlock, BlockNode, false);
        Add(Exit->FalseBlock, BlockNode, true);
      } else {
        Add(ExitHeader->Args[0], BlockNode, false);
      }
    }
  }

  IR::Ref UniqueFalseSource(IR::Ref Target) const {
    // The first block also has an implicit entry edge.
    if (Target == FirstBlock) return nullptr;
    const auto It = Edges.find(Target);
    return It != Edges.end() && It->second.Count == 1 ? It->second.FalseSource : nullptr;
  }
};

bool IsSMCFlagResultBlock(IR::IRListView &CurrentIR, IR::Ref TargetBlockNode, IR::Ref CodeNode) {
  if (TargetBlockNode == nullptr ||
      CurrentIR.GetOp<IR::IROp_Header>(TargetBlockNode)->Op != IR::OP_CODEBLOCK) {
    return false;
  }
  // A separately callable entry has an implicit incoming edge even when it
  // is not the first block; predecessor SSA values do not dominate that entry.
  if (CurrentIR.GetOp<IR::IROp_CodeBlock>(TargetBlockNode)->EntryPoint) return false;
  for (auto [FirstBlock, Header] : CurrentIR.GetBlocks()) {
    (void)Header;
    if (TargetBlockNode == FirstBlock) return false;
    break;
  }
  uint32_t CodeIndex = 0;
  for (auto [Node, Header] : CurrentIR.GetCode(TargetBlockNode)) {
    ++CodeIndex;
    if ((CodeIndex == 1 && Header->Op != IR::OP_BEGINBLOCK) ||
        (CodeIndex == 2 && (Node != CodeNode || Header->Op != IR::OP_CONDJUMP)) ||
        (CodeIndex == 3 && Header->Op != IR::OP_ENDBLOCK) || CodeIndex > 3) {
      return false;
    }
  }
  return CodeIndex == 3;
}

// This is deliberately limited to the full-SMC guard shape currently emitted
// by the Wasm frontend. It preserves the producer and its materialized flags:
// the failure edge can deopt, while the unique successful edge can compare the
// arithmetic SSA result or the original operands of a SubNZCV producer.
bool FoldSMCGuardedFlagResultBranch(IR::IREmitter *IREmit,
                                    IR::IRListView &CurrentIR,
                                    IR::IROp_CondJump *Op, IR::Ref CodeNode,
                                    IR::Ref TargetBlockNode, IR::Ref SourceBlockNode) {
  if (!Op->FromNZCV || !IsSMCCompareBranchCondition(Op->Cond) || SourceBlockNode == nullptr ||
      !IsSMCFlagResultBlock(CurrentIR, TargetBlockNode, CodeNode)) {
    return false;
  }

  IR::Ref GuardNode = nullptr;
  IR::IROp_Header *GuardHeader = nullptr;
  if (!GetBlockExit(CurrentIR, SourceBlockNode, GuardNode, GuardHeader) ||
      GuardHeader->Op != IR::OP_CONDJUMP) {
    return false;
  }

  const auto *Guard = CurrentIR.GetOp<IR::IROp_CondJump>(GuardNode);
  if (Guard->FromNZCV || Guard->Cond != IR::CondClass::NEQ ||
      !IsNode(CurrentIR, Guard->FalseBlock, TargetBlockNode) ||
      IsNode(CurrentIR, Guard->TrueBlock, TargetBlockNode) ||
      !IsZeroNode(CurrentIR, Guard->Cmp2)) {
    return false;
  }

  if (Guard->Cmp1.IsInvalid() || !Guard->Cmp1.IsPointer()) {
    return false;
  }
  const IR::Ref GuardOrNode = CurrentIR.GetNode(Guard->Cmp1);
  const auto *GuardOrHeader = CurrentIR.GetOp<IR::IROp_Header>(GuardOrNode);
  if (GuardOrHeader->Op != IR::OP_OR) {
    return false;
  }
  const auto *GuardOr = CurrentIR.GetOp<IR::IROp_Or>(GuardOrNode);

  IR::Ref ProducerNode = nullptr;
  IR::Ref ValidateNode = nullptr;
  IR::Ref OrNode = nullptr;
  IR::Ref LoadNZCVNode = nullptr;
  IR::Ref XorNode = nullptr;
  IR::Ref StoreNZCVNode = nullptr;
  uint32_t ProducerCount = 0;
  uint32_t ValidateCount = 0;
  uint32_t OrCount = 0;
  uint32_t LoadNZCVCount = 0;
  uint32_t XorCount = 0;
  uint32_t StoreNZCVCount = 0;
  uint32_t GuestOpcodeCount = 0;

  for (auto [Node, Header] : CurrentIR.GetCode(SourceBlockNode)) {
    if (Node == GuardNode) {
      break;
    }

    if (ProducerNode == nullptr) {
      if (Header->Op == IR::OP_ADDWITHFLAGS ||
          Header->Op == IR::OP_SUBWITHFLAGS || Header->Op == IR::OP_SUBNZCV) {
        ++ProducerCount;
        ProducerNode = Node;
        if ((Header->Size != IR::OpSize::i32Bit &&
             Header->Size != IR::OpSize::i64Bit) ||
            (Header->Op == IR::OP_SUBNZCV ? Node->GetUses() != 0
                                          : Node->GetUses() == 0)) {
          return false;
        }
      }
      continue;
    }

    switch (Header->Op) {
    // These instructions preserve NZCV and are present around the guest
    // register/flag materialization and the SMC check.
    case IR::OP_STOREREGISTER:
    case IR::OP_STOREPF:
    case IR::OP_STOREAF:
      if (ValidateCount != 0) {
        return false;
      }
      break;
    case IR::OP_GUESTOPCODE:
      if (ValidateCount != 0) {
        return false;
      }
      ++GuestOpcodeCount;
      break;
    case IR::OP_CONSTANT:
    case IR::OP_INLINECONSTANT:
    case IR::OP_ENTRYPOINTOFFSET:
      break;
    case IR::OP_VALIDATECODEBYTES:
      if (ValidateCount != 0 || OrCount != 0 || LoadNZCVCount != 0 ||
          XorCount != 0 || StoreNZCVCount != 0) {
        return false;
      }
      ++ValidateCount;
      ValidateNode = Node;
      break;
    case IR::OP_OR:
      if (ValidateCount != 1 || OrCount != 0 || LoadNZCVCount != 0 ||
          XorCount != 0 || StoreNZCVCount != 0) {
        return false;
      }
      ++OrCount;
      OrNode = Node;
      break;
    case IR::OP_LOADNZCV:
      if (OrCount != 1 || LoadNZCVCount != 0 || XorCount != 0 ||
          StoreNZCVCount != 0) {
        return false;
      }
      ++LoadNZCVCount;
      LoadNZCVNode = Node;
      break;
    case IR::OP_XOR:
      if (LoadNZCVCount != 1 || XorCount != 0 || StoreNZCVCount != 0) {
        return false;
      }
      ++XorCount;
      XorNode = Node;
      break;
    case IR::OP_STORENZCV:
      if (XorCount != 1 || StoreNZCVCount != 0) {
        return false;
      }
      ++StoreNZCVCount;
      StoreNZCVNode = Node;
      break;
    default:
      return false;
    }
  }

  const bool HasNoNZCVMaterialization =
      LoadNZCVCount == 0 && XorCount == 0 && StoreNZCVCount == 0;
  const bool HasCompleteNZCVMaterialization =
      LoadNZCVCount == 1 && XorCount == 1 && StoreNZCVCount == 1;
  if (ProducerCount != 1 || ValidateCount != 1 || OrCount != 1 ||
      (!HasNoNZCVMaterialization && !HasCompleteNZCVMaterialization) ||
      GuestOpcodeCount != 1 || OrNode != GuardOrNode) {
    return false;
  }

  const auto *ValidateHeader = CurrentIR.GetOp<IR::IROp_Header>(ValidateNode);
  const auto *Validate =
      CurrentIR.GetOp<IR::IROp_ValidateCodeBytes>(ValidateNode);
  const bool OrIsValidateResult =
      GuardOrHeader->Size == ValidateHeader->Size &&
      ((IsNode(CurrentIR, GuardOr->Src1, ValidateNode) &&
        IsZeroNode(CurrentIR, GuardOr->Src2)) ||
       (IsNode(CurrentIR, GuardOr->Src2, ValidateNode) &&
        IsZeroNode(CurrentIR, GuardOr->Src1)));
  bool PreservesSignedComparisonFlags = HasNoNZCVMaterialization;
  if (HasCompleteNZCVMaterialization) {
    const auto *LoadNZCVHeader = CurrentIR.GetOp<IR::IROp_Header>(LoadNZCVNode);
    const auto *XorHeader = CurrentIR.GetOp<IR::IROp_Header>(XorNode);
    const auto *StoreNZCVHeader =
        CurrentIR.GetOp<IR::IROp_Header>(StoreNZCVNode);
    const auto *Xor = CurrentIR.GetOp<IR::IROp_Xor>(XorNode);
    const auto *StoreNZCV = CurrentIR.GetOp<IR::IROp_StoreNZCV>(StoreNZCVNode);
    if (Xor->Src1.IsInvalid() || Xor->Src2.IsInvalid() || !Xor->Src1.IsPointer() || !Xor->Src2.IsPointer()) {
      return false;
    }
    const IR::Ref XorSrc1 = CurrentIR.GetNode(Xor->Src1);
    const IR::Ref XorSrc2 = CurrentIR.GetNode(Xor->Src2);
    PreservesSignedComparisonFlags =
      LoadNZCVHeader->Op == IR::OP_LOADNZCV &&
      LoadNZCVHeader->Size == IR::OpSize::i32Bit &&
      XorHeader->Size == IR::OpSize::i32Bit &&
      StoreNZCVHeader->Size == IR::OpSize::i32Bit &&
      ((XorSrc1 == LoadNZCVNode && IsConstantNode(CurrentIR, XorSrc2, 0x20000000)) ||
       (XorSrc2 == LoadNZCVNode && IsConstantNode(CurrentIR, XorSrc1, 0x20000000))) &&
      IsNode(CurrentIR, StoreNZCV->Value, XorNode);
  }
  if (!PreservesSignedComparisonFlags || !OrIsValidateResult || Validate->CodeLength == 0 ||
      Guard->CompareSize != GuardOrHeader->Size ||
      !IsNode(CurrentIR, Guard->Cmp1, GuardOrNode)) {
    return false;
  }

  const auto *ProducerHeader = CurrentIR.GetOp<IR::IROp_Header>(ProducerNode);
  const bool SignTest = IsSignTestBranchCondition(Op->Cond);
  const bool SignedOrdering = IsSignedOrderingBranchCondition(Op->Cond);
  // A flag-setting subtraction can write its result to the guest register
  // that supplied an input. Keep signed ordering on the saved NZCV across
  // the guard until original operands can be carried independently of that
  // writeback. A compare has no result to write back.
  if (SignedOrdering && ProducerHeader->Op != IR::OP_SUBNZCV) {
    return false;
  }
  if (SignTest && ProducerHeader->Op != IR::OP_SUBNZCV && ProducerHeader->Op != IR::OP_SUBWITHFLAGS) {
    return false;
  }
  IR::Ref CompareLeft = ProducerNode;
  IR::Ref CompareRight = nullptr;
  if (ProducerHeader->Op == IR::OP_SUBNZCV) {
    // CMP is a subtraction whose result is not written. For its dead NZCV
    // branch, compare the original operands at the same width and retain the
    // SubNZCV producer for the deopt/guest flag state.
    const auto *Compare = CurrentIR.GetOp<IR::IROp_SubNZCV>(ProducerNode);
    if (Compare->Src1.IsInvalid() || Compare->Src2.IsInvalid() || !Compare->Src1.IsPointer() || !Compare->Src2.IsPointer()) {
      return false;
    }
    CompareLeft = CurrentIR.GetNode(Compare->Src1);
    CompareRight = CurrentIR.GetNode(Compare->Src2);
  } else {
    const auto SavedWriteCursor = IREmit->GetWriteCursor();
    IREmit->SetWriteCursorBefore(CodeNode);
    CompareRight = IREmit->_InlineConstant(SignTest ? IR::OpSizeAsBits(ProducerHeader->Size) - 1 : 0);
    IREmit->SetWriteCursor(SavedWriteCursor);
  }

  IREmit->ReplaceNodeArgument(CodeNode, 0, CompareLeft);
  IREmit->ReplaceNodeArgument(CodeNode, 1, CompareRight);
  Op->FromNZCV = false;
  Op->CompareSize = ProducerHeader->Size;
  if (SignTest && ProducerHeader->Op == IR::OP_SUBWITHFLAGS) {
    Op->Cond = Op->Cond == IR::CondClass::MI ? IR::CondClass::TSTNZ : IR::CondClass::TSTZ;
  }
  return true;
}
} // namespace

void NormalizeWasmSMCBranches(IR::IREmitter *IREmit) {
  if (IREmit == nullptr) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  struct Candidate {
    IR::Ref Block;
    IR::Ref Exit;
  };
  thread_local std::vector<Candidate> Candidates;
  Candidates.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    IR::Ref ExitNode = nullptr;
    IR::IROp_Header *ExitHeader = nullptr;
    if (!GetBlockExit(CurrentIR, BlockNode, ExitNode, ExitHeader) ||
        ExitHeader->Op != IR::OP_CONDJUMP) {
      continue;
    }

    auto *Branch = CurrentIR.GetOp<IR::IROp_CondJump>(ExitNode);
    if (!Branch->FromNZCV || !IsSMCCompareBranchCondition(Branch->Cond) ||
        !IsSMCFlagResultBlock(CurrentIR, BlockNode, ExitNode)) {
      continue;
    }

    Candidates.push_back({BlockNode, ExitNode});
  }
  if (Candidates.empty()) return;

  // Folding changes operands/FromNZCV only, so one explicit-edge index stays
  // valid for the complete normalization pass.
  const SMCIncomingIndex Incoming{CurrentIR};
  for (const auto &Candidate : Candidates) {
    FoldSMCGuardedFlagResultBranch(IREmit, CurrentIR,
                                  CurrentIR.GetOp<IR::IROp_CondJump>(Candidate.Exit), Candidate.Exit,
                                  Candidate.Block, Incoming.UniqueFalseSource(Candidate.Block));
  }
}

bool FoldDeadCompareBranch(IR::IREmitter *IREmit, IR::IRListView &CurrentIR,
                           IR::IROp_CondJump *Op, IR::Ref CodeNode) {
  if (IREmit == nullptr || Op == nullptr || CodeNode == nullptr || CurrentIR.PostRA() ||
      CurrentIR.GetOp<IR::IROp_Header>(CodeNode)->Op != IR::OP_CONDJUMP ||
      CurrentIR.GetOp<IR::IROp_CondJump>(CodeNode) != Op || !Op->FromNZCV ||
      (!IsIntegerCompareCondition(Op->Cond) && !IsSignTestBranchCondition(Op->Cond))) {
    return false;
  }

  auto PrevWrap = CodeNode->Header.Previous;
  if (PrevWrap.IsInvalid()) {
    return false;
  }

  if (CurrentIR.GetOp<IR::IROp_Header>(PrevWrap)->Op == IR::OP_BEGINBLOCK && IsSMCCompareBranchCondition(Op->Cond)) {
    const auto *Begin = CurrentIR.GetOp<IR::IROp_BeginBlock>(PrevWrap);
    if (!Begin->BlockHeader.IsInvalid()) {
      const auto Target = CurrentIR.GetNode(Begin->BlockHeader);
      if (IsSMCFlagResultBlock(CurrentIR, Target, CodeNode)) {
        const SMCIncomingIndex Incoming{CurrentIR};
        if (FoldSMCGuardedFlagResultBranch(IREmit, CurrentIR, Op, CodeNode, Target, Incoming.UniqueFalseSource(Target))) {
          return true;
        }
      }
    }
  }

  const auto SkipFlagNeutral = [&](IR::Ref Node) {
    while (Node != nullptr && IsFlagNeutralGap(CurrentIR, Node)) {
      Node = PreviousNode(CurrentIR, Node);
    }
    return Node;
  };

  auto PrevNode = SkipFlagNeutral(CurrentIR.GetNode(PrevWrap));
  CarryNormalization Carry {};
  if (PrevNode && (IsSignTestBranchCondition(Op->Cond) || IsZeroTestBranchCondition(Op->Cond)) &&
      CurrentIR.GetOp<IR::IROp_Header>(PrevNode)->Op == IR::OP_STORENZCV) {
    // The frontend's carry inversion changes neither ZF nor SF. Fold only
    // the exact one-use chain when both successors have dead flags.
    Carry = MatchCarryNormalization(CurrentIR, PrevNode);
    if (!Carry.Store) {
      return false;
    }
    PrevNode = SkipFlagNeutral(PreviousNode(CurrentIR, Carry.Load));
  }

  if (!PrevNode) {
    return false;
  }
  auto* Prev = CurrentIR.GetOp<IR::IROp_Header>(PrevNode);
  if (Prev->Op == IR::OP_TESTNZ || Prev->Op == IR::OP_TESTZ) {
    if (!FoldTestBranch(IREmit, CurrentIR, Op, CodeNode, PrevNode)) {
      return false;
    }
    if (Carry.Store) {
      const auto Cursor = IREmit->GetWriteCursor();
      if (Cursor == Carry.Store || Cursor == Carry.Xor || Cursor == Carry.Constant || Cursor == Carry.Load) {
        IREmit->SetWriteCursor(CodeNode);
      }
      IREmit->Remove(Carry.Store);
      IREmit->Remove(Carry.Xor);
      IREmit->Remove(Carry.Load);
      if (Carry.Constant->GetUses() == 0) {
        IREmit->Remove(Carry.Constant);
      }
    }
    return true;
  }

  // Only TEST consumes the matched carry-normalization chain above. A
  // direct dead subtraction can instead use the ordinary subtraction sign test.
  if (Carry.Store || (IsSignTestBranchCondition(Op->Cond) && Prev->Op != IR::OP_SUBNZCV && Prev->Op != IR::OP_SUBWITHFLAGS)) {
    return false;
  }

  if (Prev->Op == IR::OP_ADDNZCV) {
    return FoldAddZeroBranch(IREmit, CurrentIR, Op, CodeNode, PrevNode);
  }

  if (Prev->Op == IR::OP_ADDWITHFLAGS) {
    return FoldAddWithFlagsZeroBranch(IREmit, CurrentIR, Op, CodeNode, PrevNode);
  }

  if (Prev->Op == IR::OP_SUBWITHFLAGS) {
    return FoldSubWithFlagsBranch(IREmit, CurrentIR, Op, CodeNode, PrevNode);
  }

  if (Prev->Op != IR::OP_SUBNZCV ||
      (Prev->Size != IR::OpSize::i32Bit && Prev->Size != IR::OpSize::i64Bit)) {
    return false;
  }

  auto CompareNode = PrevNode;
  // SubNZCV has no SSA result. Refuse to unlink a malformed or extended IR op
  // if it has acquired a value use; its flag side effect is dead by contract.
  if (CompareNode->GetUses() != 0) {
    return false;
  }

  const auto* Compare = CurrentIR.GetOp<IR::IROp_SubNZCV>(CompareNode);
  if (Compare->Src1.IsInvalid() || Compare->Src2.IsInvalid() || !Compare->Src1.IsPointer() || !Compare->Src2.IsPointer()) {
    return false;
  }
  IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(Compare->Src1));
  IREmit->ReplaceNodeArgument(CodeNode, 1, CurrentIR.GetNode(Compare->Src2));
  Op->FromNZCV = false;
  Op->CompareSize = Compare->Header.Size;
  if (IREmit->GetWriteCursor() == CompareNode) {
    IREmit->SetWriteCursor(CodeNode);
  }
  IREmit->Remove(CompareNode);
  return true;
}

namespace {
// Z2 W539: Single L1-hot OP_LAST+1 table replacing the 90+-case IsNZCVReaderOp
// switch, IsUnconditionalNZCVWriterOp switch, and forward-scan switch in
// NormalizeWasmDeadFlagALU (shared with NormalizeWasmFlagSelects; 100% identical).
static constexpr size_t kDfOpTableSize = static_cast<size_t>(IR::IROps::OP_LAST) + 1;
constexpr uint8_t kDfReader = 1u << 0;
constexpr uint8_t kDfWriter = 1u << 1;
constexpr uint8_t kDfSkip   = 1u << 2;
constexpr uint8_t kDfCand   = 1u << 3;
constexpr uint8_t kDfFlagNeutral = 1u << 4;
static constexpr auto kDeadFlagOpFlags = []() constexpr {
  std::array<uint8_t, kDfOpTableSize> T {};
  auto Set = [&](IR::IROps Op, uint8_t Bits) constexpr {
    const size_t Idx = static_cast<size_t>(Op);
    if (Idx < kDfOpTableSize) T[Idx] |= Bits;
  };
  for (IR::IROps Op : {
      IR::OP_ADC, IR::OP_ADCNZCV, IR::OP_ADCWITHFLAGS, IR::OP_ADCZERO,
      IR::OP_ADCZEROWITHFLAGS, IR::OP_ATOMICFETCHADD, IR::OP_ATOMICFETCHAND, IR::OP_ATOMICFETCHCLR,
      IR::OP_ATOMICFETCHNEG, IR::OP_ATOMICFETCHOR, IR::OP_ATOMICFETCHSUB, IR::OP_ATOMICFETCHXOR,
      IR::OP_ATOMICSWAP, IR::OP_AXFLAG, IR::OP_BREAK, IR::OP_CACHELINECLEAN,
      IR::OP_CACHELINECLEAR, IR::OP_CACHELINEZERO, IR::OP_CALLBACKRETURN, IR::OP_CARRYINVERT,
      IR::OP_CAS, IR::OP_CASPAIR, IR::OP_CONTEXTCLEAR, IR::OP_CPUID,
      IR::OP_CYCLECOUNTER, IR::OP_DIV, IR::OP_LOADCONTEXTINDEXED, IR::OP_LOADCONTEXTPAIR,
      IR::OP_LOADMEM, IR::OP_LOADMEMPAIR, IR::OP_LOADMEMTSO, IR::OP_LOADNZCV,
      IR::OP_MEMCPY, IR::OP_MEMSET, IR::OP_NZCVSELECT, IR::OP_NZCVSELECTINCREMENT,
      IR::OP_NZCVSELECTV, IR::OP_POP, IR::OP_POPTWO, IR::OP_PROCESSORID,
      IR::OP_PUSH, IR::OP_PUSHTWO, IR::OP_RDRAND, IR::OP_RMIFNZCV,
      IR::OP_RMWHANDLE, IR::OP_SBB, IR::OP_SBBNZCV, IR::OP_SBBWITHFLAGS,
      IR::OP_STORECONTEXTINDEXED, IR::OP_STORECONTEXTPAIR, IR::OP_STOREMEM, IR::OP_STOREMEMPAIR,
      IR::OP_STOREMEMTSO, IR::OP_STORESTACKMEM, IR::OP_SYSCALL, IR::OP_TELEMETRYSETVALUE,
      IR::OP_THUNK, IR::OP_UDIV, IR::OP_VBROADCASTFROMMEM, IR::OP_VLOADNONTEMPORAL,
      IR::OP_VLOADTWOGPRS, IR::OP_VLOADVECTORELEMENT, IR::OP_VLOADVECTORGATHERMASKED, IR::OP_VLOADVECTORGATHERMASKEDQPS,
      IR::OP_VLOADVECTORMASKED, IR::OP_VSTORENONTEMPORAL, IR::OP_VSTORENONTEMPORALPAIR, IR::OP_VSTOREVECTORELEMENT,
      IR::OP_VSTOREVECTORMASKED, IR::OP_WASMCHECKALIGNMENT, IR::OP_WASMCHECKMXCSR, IR::OP_WASMCHECKX87PENDINGINVALID,
      IR::OP_WASMCHECKXSTATE, IR::OP_WASMGATHERBEGIN, IR::OP_WASMGATHEREND, IR::OP_WASMLOADMEM,
      IR::OP_WASMLOADMEMTSO, IR::OP_WASMLOADSEGMENTDESCRIPTOR, IR::OP_WASMLOADVECTORMASKED, IR::OP_WASMREPMEMCPY32,
      IR::OP_WASMREPMEMSET32, IR::OP_WASMSYSCALL, IR::OP_WASMVBROADCASTFROMMEM, IR::OP_WASMVLOADCONTEXTELEMENT,
      IR::OP_WASMVLOADNONTEMPORAL, IR::OP_WASMVLOADVECTORELEMENT, IR::OP_WASMVLOADVECTORGATHERMASKED, IR::OP_WASMVLOADVECTORGATHERMASKEDQPS,
      IR::OP_WASMX87BINARYSTACK, IR::OP_WASMX87EXAMINE, IR::OP_WASMX87EXTRACT, IR::OP_WASMX87INTEGERSTORE,
      IR::OP_WASMX87LOADNARROW, IR::OP_WASMX87REMAINDER, IR::OP_WASMX87SQRT, IR::OP_WASMX87TRIG,
      IR::OP_WASMX87WAIT, IR::OP_XGETBV,
  }) {
    Set(Op, kDfReader);
  }
  for (IR::IROps Op : {
      IR::OP_ADDNZCV, IR::OP_ADDWITHFLAGS, IR::OP_ANDWITHFLAGS, IR::OP_STORENZCV,
      IR::OP_SUBNZCV, IR::OP_SUBWITHFLAGS, IR::OP_TESTNZ, IR::OP_TESTZ,
  }) {
    Set(Op, kDfWriter);
  }
  for (IR::IROps Op : {
      IR::OP_BEGINBLOCK, IR::OP_ENDBLOCK, IR::OP_INVALIDATEFLAGS, IR::OP_INLINECONSTANT,
      IR::OP_INLINEENTRYPOINTOFFSET, IR::OP_CONSTANT, IR::OP_ENTRYPOINTOFFSET,
  }) {
    Set(Op, kDfSkip);
  }
  for (IR::IROps Op : {
      IR::OP_ADDWITHFLAGS, IR::OP_SUBWITHFLAGS, IR::OP_ANDWITHFLAGS, IR::OP_SUBNZCV,
      IR::OP_ADDNZCV, IR::OP_TESTNZ, IR::OP_TESTZ, IR::OP_CARRYINVERT,
  }) {
    Set(Op, kDfCand);
  }
  for (IR::IROps Op : {
      IR::OP_ADD, IR::OP_ADDSHIFT, IR::OP_AND, IR::OP_ASHR,
      IR::OP_BFE, IR::OP_CONSTANT, IR::OP_COPY, IR::OP_INLINECONSTANT,
      IR::OP_LOADCONTEXT, IR::OP_LOADREGISTER, IR::OP_LSHL, IR::OP_LSHR,
      IR::OP_MUL, IR::OP_NOT, IR::OP_OR, IR::OP_PARITY,
      IR::OP_SBFE, IR::OP_SUB, IR::OP_SUBSHIFT, IR::OP_WASMABS,
      IR::OP_WASMADDRSCALEADD, IR::OP_WASMBITFIELDANDSHIFT, IR::OP_WASMBITSELECT, IR::OP_WASMEXTENDALU,
      IR::OP_WASMFLOATMULADD, IR::OP_WASMMADD, IR::OP_WASMMASKALU, IR::OP_WASMMINMAX,
      IR::OP_WASMROTXOR, IR::OP_WASMSHIFTALU, IR::OP_WASMTHREEWAYCMP, IR::OP_WASMVECTORFLOATMULADD,
      IR::OP_WASMXORMUL, IR::OP_XOR,
  }) {
    Set(Op, kDfFlagNeutral);
  }
  return T;
}();

inline uint8_t DeadFlagOpFlag(IR::IROps Op) noexcept {
  const size_t Idx = static_cast<size_t>(Op);
  return (Idx < kDfOpTableSize) ? kDeadFlagOpFlags[Idx] : 0u;
}

inline bool IsNZCVReaderOp(const IR::IRListView&, const IR::IROp_Header* Header) noexcept {
  const IR::IROps Op = Header->Op;
  if (Op == IR::OP_CONDJUMP) {
    return reinterpret_cast<const IR::IROp_CondJump*>(Header)->FromNZCV;
  }
  if (Op == IR::OP_NEG) {
    return reinterpret_cast<const IR::IROp_Neg*>(Header)->Cond != IR::CondClass::AL;
  }
  return (DeadFlagOpFlag(Op) & kDfReader) != 0u;
}

inline bool IsUnconditionalNZCVWriterOp(IR::IROps Op) noexcept {
  return (DeadFlagOpFlag(Op) & kDfWriter) != 0u;
}
} // namespace

void NormalizeWasmDeadFlagALU(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  // Z2 W557: Cache Header + DfFlags and skip kDfFlagNeutral ops (~50% of IR) in forward scan;
  // single thread_local scratch struct cuts TLS guards in half.
  struct DfNode {
    IR::Ref Node;
    IR::IROp_Header* Header;
    uint8_t Flags;
  };
  struct DfScratch {
    std::vector<DfNode> Nodes;
    std::vector<IR::Ref> ToRemove;
  };
  thread_local DfScratch S;
  if (!S.Nodes.empty()) S.Nodes.clear();
  if (!S.ToRemove.empty()) S.ToRemove.clear();

  static_assert((kDeadFlagOpFlags[static_cast<size_t>(IR::OP_GUESTOPCODE)] & kDfFlagNeutral) == 0u);
  static_assert((kDeadFlagOpFlags[static_cast<size_t>(IR::OP_STOREMEMTSO)] & kDfFlagNeutral) == 0u);
  static_assert((kDeadFlagOpFlags[static_cast<size_t>(IR::OP_WASMLOADMEMTSO)] & kDfFlagNeutral) == 0u);
  static_assert((kDeadFlagOpFlags[static_cast<size_t>(IR::OP_CONDJUMP)] & kDfFlagNeutral) == 0u);
  static_assert((kDeadFlagOpFlags[static_cast<size_t>(IR::OP_NEG)] & kDfFlagNeutral) == 0u);

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    if (!S.Nodes.empty()) S.Nodes.clear();
    // Z2 W578: Skip pushing ops strictly before the first kDfCand (backward loop
    // only rewrites kDfCand entries, so earlier ops cannot affect any rewrite).
    bool BlockHasDeadCand = false;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      const uint8_t DfFlags = DeadFlagOpFlag(Header->Op);
      if ((DfFlags & (kDfSkip | kDfFlagNeutral)) != 0u) {
        continue;
      }
      if ((DfFlags & kDfCand) != 0u) {
        BlockHasDeadCand = true;
        S.Nodes.push_back({Node, const_cast<IR::IROp_Header*>(Header), DfFlags});
      } else if (BlockHasDeadCand) {
        S.Nodes.push_back({Node, const_cast<IR::IROp_Header*>(Header), DfFlags});
      }
    }
    if (!BlockHasDeadCand) {
      continue;
    }
    bool NZCVDeadAfter = false;
    bool SawStoreMemTSOInInsn = false;
    for (size_t I = S.Nodes.size(); I-- > 0;) {
      const DfNode Entry = S.Nodes[I];
      IR::Ref Node = Entry.Node;
      IR::IROp_Header* Header = Entry.Header;
      const IR::IROps Op = Header->Op;
      const uint8_t DfFlags = Entry.Flags;
      if (Op == IR::OP_GUESTOPCODE) {
        if (SawStoreMemTSOInInsn) {
          // H2-w356: Standalone OP_STOREMEMTSO (not paired with an
          // OP_WASMLOADMEMTSO in the same guest instruction) can fault and
          // must preserve prior NZCV.
          SawStoreMemTSOInInsn = false;
          NZCVDeadAfter = false;
        }
        continue;
      }
      if (Op == IR::OP_STOREMEMTSO) {
        SawStoreMemTSOInInsn = true;
        continue;
      }
      if (Op == IR::OP_WASMLOADMEMTSO && SawStoreMemTSOInInsn) {
        SawStoreMemTSOInInsn = false;
        NZCVDeadAfter = false;
        continue;
      }
      if (Op == IR::OP_CONDJUMP) {
        const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
        if (CJ->FromNZCV) {
          NZCVDeadAfter = false;
        }
        continue;
      }
      if (NZCVDeadAfter && Op == IR::OP_CARRYINVERT && Node->GetUses() == 0) {
        S.ToRemove.push_back(Node);
        continue;
      }
      const bool IsReader = (Op == IR::OP_NEG)
        ? (reinterpret_cast<const IR::IROp_Neg*>(Header)->Cond != IR::CondClass::AL)
        : ((DfFlags & kDfReader) != 0u);
      if (IsReader) {
        NZCVDeadAfter = false;
        continue;
      }
      if (NZCVDeadAfter && (DfFlags & kDfCand) != 0u) {
        if (Op == IR::OP_ADDWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          Header->Op = IR::OP_ADD;
          continue;
        }
        if (Op == IR::OP_SUBWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          Header->Op = IR::OP_SUB;
          continue;
        }
        if (Op == IR::OP_ANDWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          static_assert(sizeof(IR::IROp_AndWithFlags) == sizeof(IR::IROp_And));
          static_assert(offsetof(IR::IROp_AndWithFlags, Src1) == offsetof(IR::IROp_And, Src1));
          static_assert(offsetof(IR::IROp_AndWithFlags, Src2) == offsetof(IR::IROp_And, Src2));
          Header->Op = IR::OP_AND;
          continue;
        }
        if ((Op == IR::OP_SUBNZCV || Op == IR::OP_ADDNZCV ||
             Op == IR::OP_TESTNZ || Op == IR::OP_TESTZ ||
             Op == IR::OP_CARRYINVERT) &&
            Node->GetUses() == 0) {
          S.ToRemove.push_back(Node);
          continue;
        }
      }
      if ((DfFlags & kDfWriter) != 0u) {
        NZCVDeadAfter = true;
      }
    }
  }

  for (IR::Ref Node : S.ToRemove) {
    IREmit->Remove(Node);
  }
}

void NormalizeWasmFlagSelects(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  struct RewriteItem {
    IR::Ref SubNode;
    IR::Ref CarryInvertNode {nullptr};
    uint32_t SelOffset {0};
    uint32_t SelCount {0};
    bool RemoveSub {false};
  };
  // Z2 W577: Collapse 5 thread_local vectors into 1 FsScratch struct (single TLS guard)
  // and guard empty clear() calls (100% byte-exact).
  struct FsScratch {
    std::vector<RewriteItem> Rewrites;
    std::vector<IR::Ref> SelPool;
    std::vector<IR::Ref> Nodes;
    std::vector<IR::Ref> FoldNodes;
    std::vector<IR::Ref> DeadFoldOps;
  };
  thread_local FsScratch FsS;
  auto& Rewrites = FsS.Rewrites;
  auto& SelPool = FsS.SelPool;
  auto& Nodes = FsS.Nodes;
  auto& FoldNodes = FsS.FoldNodes;
  auto& DeadFoldOps = FsS.DeadFoldOps;
  if (!Rewrites.empty()) Rewrites.clear();
  if (!SelPool.empty()) SelPool.clear();
  if (!Nodes.empty()) Nodes.clear();
  if (!FoldNodes.empty()) FoldNodes.clear();

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    bool BlockHasSub = false;
    bool BlockHasNZCVSel = false;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      const IR::IROps Op = Header->Op;
      if ((Op == IR::OP_SUBNZCV || Op == IR::OP_SUBWITHFLAGS) &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
        BlockHasSub = true;
      } else if (Op == IR::OP_NZCVSELECT) {
        BlockHasNZCVSel = true;
      }
      if ((Op == IR::OP_SELECT && (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) ||
          Op == IR::OP_CONDJUMP || Op == IR::OP_SUB) {
        FoldNodes.push_back(Node);
      }
    }
    if (!BlockHasSub || !BlockHasNZCVSel) {
      continue;
    }
    // Z2 W560: Only materialize Nodes for blocks that actually contain both sub-flags and NZCVSelect.
    if (!Nodes.empty()) Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      (void)Header;
      Nodes.push_back(Node);
    }
    for (size_t I = 0; I < Nodes.size(); ++I) {
      IR::Ref SubNode = Nodes[I];
      const auto* SubHeader = CurrentIR.GetOp<IR::IROp_Header>(SubNode);
      const bool IsSubNZCV = (SubHeader->Op == IR::OP_SUBNZCV && SubNode->GetUses() == 0);
      const bool IsSubWithFlags = (SubHeader->Op == IR::OP_SUBWITHFLAGS);
      if ((!IsSubNZCV && !IsSubWithFlags) ||
          (SubHeader->Size != IR::OpSize::i32Bit && SubHeader->Size != IR::OpSize::i64Bit)) {
        continue;
      }
      const IR::OrderedNodeWrapper Src1W = IsSubNZCV
          ? CurrentIR.GetOp<IR::IROp_SubNZCV>(SubNode)->Src1
          : CurrentIR.GetOp<IR::IROp_SubWithFlags>(SubNode)->Src1;
      const IR::OrderedNodeWrapper Src2W = IsSubNZCV
          ? CurrentIR.GetOp<IR::IROp_SubNZCV>(SubNode)->Src2
          : CurrentIR.GetOp<IR::IROp_SubWithFlags>(SubNode)->Src2;
      if (Src1W.IsInvalid() || Src2W.IsInvalid() || !Src1W.IsPointer() || !Src2W.IsPointer()) {
        continue;
      }
      const uint32_t SelStart = static_cast<uint32_t>(SelPool.size());
      IR::Ref CarryInvertNode = nullptr;
      bool DeadAfter = false;
      for (size_t J = I + 1; J < Nodes.size(); ++J) {
        const auto* H = CurrentIR.GetOp<IR::IROp_Header>(Nodes[J]);
        if (H->Op == IR::OP_CARRYINVERT) {
          if (CarryInvertNode == nullptr && Nodes[J]->GetUses() == 0) {
            CarryInvertNode = Nodes[J];
            continue;
          }
          break;
        }
        if (H->Op == IR::OP_STOREPF || H->Op == IR::OP_STOREAF) {
          continue;
        }
        if (H->Op == IR::OP_STORECONTEXT) {
          const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(Nodes[J]);
          const uint64_t StoreBytes = std::max<uint64_t>(1u, IR::OpSizeAsBits(H->Size) / 8u);
          if ((Store->Offset == offsetof(FEXCore::Core::CPUState, pf_raw) &&
               StoreBytes <= sizeof(FEXCore::Core::CPUState::pf_raw)) ||
              (Store->Offset == offsetof(FEXCore::Core::CPUState, af_raw) &&
               StoreBytes <= sizeof(FEXCore::Core::CPUState::af_raw))) {
            continue;
          }
        }
        if (H->Op == IR::OP_NZCVSELECT) {
          const auto* Sel = CurrentIR.GetOp<IR::IROp_NZCVSelect>(Nodes[J]);
          const bool CondOk = CarryInvertNode != nullptr
              ? (Sel->Cond == IR::CondClass::EQ || Sel->Cond == IR::CondClass::NEQ ||
                 Sel->Cond == IR::CondClass::SLT || Sel->Cond == IR::CondClass::SLE ||
                 Sel->Cond == IR::CondClass::SGT || Sel->Cond == IR::CondClass::SGE)
              : IsIntegerCompareCondition(Sel->Cond);
          if (CondOk) {
            SelPool.push_back(Nodes[J]);
            continue;
          }
          break;
        }
        if (H->Op == IR::OP_CONDJUMP) {
          if (CurrentIR.GetOp<IR::IROp_CondJump>(Nodes[J])->FromNZCV) break;
          continue;
        }
        if (IsNZCVReaderOp(CurrentIR, H)) {
          break;
        }
        if (IsUnconditionalNZCVWriterOp(H->Op)) {
          DeadAfter = true;
          break;
        }
        if ((DeadFlagOpFlag(H->Op) & kDfFlagNeutral) == 0u &&
            !IsFlagNeutralGap(CurrentIR, Nodes[J])) {
          break;
        }
      }
      const uint32_t SelCount = static_cast<uint32_t>(SelPool.size()) - SelStart;
      if (SelCount > 0u) {
        Rewrites.push_back({SubNode, CarryInvertNode, SelStart, SelCount, DeadAfter});
      }
    }
  }

  for (const auto& Item : Rewrites) {
    CurrentIR = IREmit->ViewIR();
    const auto* SubHeader = CurrentIR.GetOp<IR::IROp_Header>(Item.SubNode);
    const bool IsSubNZCV = (SubHeader->Op == IR::OP_SUBNZCV);
    const IR::OpSize CmpSize = SubHeader->Size;
    const IR::Ref Src1 = CurrentIR.GetNode(
        IsSubNZCV ? CurrentIR.GetOp<IR::IROp_SubNZCV>(Item.SubNode)->Src1
                  : CurrentIR.GetOp<IR::IROp_SubWithFlags>(Item.SubNode)->Src1);
    const IR::Ref Src2 = CurrentIR.GetNode(
        IsSubNZCV ? CurrentIR.GetOp<IR::IROp_SubNZCV>(Item.SubNode)->Src2
                  : CurrentIR.GetOp<IR::IROp_SubWithFlags>(Item.SubNode)->Src2);
    for (uint32_t K = 0u; K < Item.SelCount; ++K) {
      const IR::Ref SelNode = SelPool[Item.SelOffset + K];
      CurrentIR = IREmit->ViewIR();
      const auto* SelOp = CurrentIR.GetOp<IR::IROp_NZCVSelect>(SelNode);
      IREmit->SetWriteCursorBefore(SelNode);
      auto NewSel = IREmit->_Select(
          SelOp->Header.Size, CmpSize, SelOp->Cond,
          Src1, Src2,
          CurrentIR.GetNode(SelOp->TrueVal), CurrentIR.GetNode(SelOp->FalseVal));
      IREmit->ReplaceUsesWithAfter(SelNode, NewSel.Node, SelNode);
      IREmit->Remove(SelNode);
    }
    if (Item.RemoveSub) {
      if (Item.CarryInvertNode != nullptr) {
        IREmit->Remove(Item.CarryInvertNode);
      }
      if (IsSubNZCV) {
        IREmit->Remove(Item.SubNode);
      } else {
        CurrentIR = IREmit->ViewIR();
        CurrentIR.GetOp<IR::IROp_Header>(Item.SubNode)->Op = IR::OP_SUB;
      }
    }
  }

  // Fold OP_SELECT comparing two operands and selecting between those same two operands into OP_WASMMINMAX,
  // and fold OP_AND + OP_CONDJUMP(EQ/NEQ, 0) into TSTZ/TSTNZ.
  // Z2 W531: Reuse FoldNodes collected in Pass 1 (skip full second IR walk when no NZCVSelect rewrite occurred).
  CurrentIR = IREmit->ViewIR();
  if (!Rewrites.empty()) {
    if (!FoldNodes.empty()) FoldNodes.clear();
    for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
      (void)BlockHeader;
      for (auto [CodeNode, OpHeader] : CurrentIR.GetCode(BlockNode)) {
        if ((OpHeader->Op == IR::OP_SELECT &&
             (OpHeader->Size == IR::OpSize::i32Bit || OpHeader->Size == IR::OpSize::i64Bit)) ||
            OpHeader->Op == IR::OP_CONDJUMP || OpHeader->Op == IR::OP_SUB) {
          FoldNodes.push_back(CodeNode);
        }
      }
    }
  }
  if (!DeadFoldOps.empty()) DeadFoldOps.clear();
  for (IR::Ref Node : FoldNodes) {
    const auto* H = CurrentIR.GetOp<IR::IROp_Header>(Node);
    if (H->Op == IR::OP_SELECT &&
        (H->Size == IR::OpSize::i32Bit || H->Size == IR::OpSize::i64Bit)) {
      const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(Node);
      if (Sel->CompareSize == H->Size &&
          !Sel->Cmp1.IsInvalid() && !Sel->Cmp2.IsInvalid() &&
          !Sel->TrueVal.IsInvalid() && !Sel->FalseVal.IsInvalid()) {
        auto UnwrapLow32 = [&](IR::OrderedNodeWrapper W) -> IR::OrderedNodeWrapper {
          if (H->Size == IR::OpSize::i32Bit && W.IsPointer()) {
            const IR::Ref R = CurrentIR.GetNode(W);
            const auto* RH = CurrentIR.GetOp<IR::IROp_Header>(R);
            if (RH->Op == IR::OP_BFE) {
              const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(R);
              if (B->Width == 32 && B->lsb == 0 && !B->Src.IsInvalid()) {
                return B->Src;
              }
            }
          }
          return W;
        };
        auto SameWrap = [](IR::OrderedNodeWrapper A, IR::OrderedNodeWrapper B) -> bool {
          return A.NodeOffset == B.NodeOffset;
        };
        const IR::OrderedNodeWrapper C1 = UnwrapLow32(Sel->Cmp1);
        const IR::OrderedNodeWrapper C2 = UnwrapLow32(Sel->Cmp2);
        const IR::OrderedNodeWrapper TV = UnwrapLow32(Sel->TrueVal);
        const IR::OrderedNodeWrapper FV = UnwrapLow32(Sel->FalseVal);
        const bool Normal = (SameWrap(TV, C1) && SameWrap(FV, C2));
        const bool Swapped = (SameWrap(TV, C2) && SameWrap(FV, C1));
        if (Normal || Swapped) {
          uint8_t Kind = 255;
          switch (Sel->Cond) {
          case IR::CondClass::SLT:
          case IR::CondClass::SLE: Kind = Normal ? 0 : 1; break;
          case IR::CondClass::SGT:
          case IR::CondClass::SGE: Kind = Normal ? 1 : 0; break;
          case IR::CondClass::ULT:
          case IR::CondClass::ULE: Kind = Normal ? 2 : 3; break;
          case IR::CondClass::UGT:
          case IR::CondClass::UGE: Kind = Normal ? 3 : 2; break;
          default: break;
          }
          if (Kind <= 3) {
            IREmit->SetWriteCursorBefore(Node);
            if (C1.IsPointer()) CurrentIR.GetNode(C1)->AddUse();
            if (C2.IsPointer()) CurrentIR.GetNode(C2)->AddUse();
            auto MinMax = IREmit->_WasmMinMax(H->Size, C1, C2, Kind);
            IREmit->ReplaceUsesWithAfter(Node, MinMax.Node, Node);
            CurrentIR = IREmit->ViewIR();
            DeadFoldOps.push_back(Node);
          }
        } else {
          auto IsConstZero = [&](IR::OrderedNodeWrapper W) -> bool {
            if (!W.IsPointer()) return false;
            const IR::Ref R = CurrentIR.GetNode(W);
            const auto* RH = CurrentIR.GetOp<IR::IROp_Header>(R);
            if (RH->Op == IR::OP_CONSTANT) {
              return CurrentIR.GetOp<IR::IROp_Constant>(R)->Constant == 0;
            }
            if (RH->Op == IR::OP_INLINECONSTANT) {
              return CurrentIR.GetOp<IR::IROp_InlineConstant>(R)->Constant == 0;
            }
            return false;
          };
          auto UnwrapCopy = [&](IR::OrderedNodeWrapper W) -> IR::OrderedNodeWrapper {
            while (W.IsPointer() &&
                   CurrentIR.GetOp<IR::IROp_Header>(CurrentIR.GetNode(W))->Op == IR::OP_COPY) {
              const auto* Cp = CurrentIR.GetOp<IR::IROp_Copy>(CurrentIR.GetNode(W));
              if (Cp->Source.IsInvalid()) break;
              W = Cp->Source;
            }
            return W;
          };
          auto MatchNegOf = [&](IR::OrderedNodeWrapper CandW, IR::OrderedNodeWrapper XW) -> bool {
            CandW = UnwrapCopy(CandW);
            if (!CandW.IsPointer()) return false;
            const IR::Ref Cand = CurrentIR.GetNode(CandW);
            const auto* CH = CurrentIR.GetOp<IR::IROp_Header>(Cand);
            if (CH->Size != H->Size) return false;
            if (CH->Op == IR::OP_NEG) {
              const auto* Neg = CurrentIR.GetOp<IR::IROp_Neg>(Cand);
              return !Neg->Src.IsInvalid() && SameWrap(UnwrapCopy(UnwrapLow32(Neg->Src)), XW);
            }
            if (CH->Op == IR::OP_SUB) {
              const auto* Sub = CurrentIR.GetOp<IR::IROp_Sub>(Cand);
              return !Sub->Src1.IsInvalid() && !Sub->Src2.IsInvalid() &&
                     IsConstZero(Sub->Src1) &&
                     SameWrap(UnwrapCopy(UnwrapLow32(Sub->Src2)), XW);
            }
            if (CH->Op == IR::OP_SUBWITHFLAGS) {
              const auto* SubWF = CurrentIR.GetOp<IR::IROp_SubWithFlags>(Cand);
              return !SubWF->Src1.IsInvalid() && !SubWF->Src2.IsInvalid() &&
                     IsConstZero(SubWF->Src1) &&
                     SameWrap(UnwrapCopy(UnwrapLow32(SubWF->Src2)), XW);
            }
            return false;
          };
          IR::OrderedNodeWrapper XW {};
          bool ZeroOnRight = false;
          if (IsConstZero(C2)) {
            XW = UnwrapCopy(C1);
            ZeroOnRight = true;
          } else if (IsConstZero(C1)) {
            XW = UnwrapCopy(C2);
            ZeroOnRight = false;
          }
          if (!XW.IsInvalid()) {
            const IR::OrderedNodeWrapper TVBase = UnwrapCopy(TV);
            const IR::OrderedNodeWrapper FVBase = UnwrapCopy(FV);
            const bool TrueIsX = (SameWrap(TVBase, XW) && MatchNegOf(FVBase, XW));
            const bool TrueIsNeg = (SameWrap(FVBase, XW) && MatchNegOf(TVBase, XW));
            bool ValidAbs = false;
            if (TrueIsNeg) {
              if (ZeroOnRight) {
                ValidAbs = (Sel->Cond == IR::CondClass::SLT || Sel->Cond == IR::CondClass::SLE);
              } else {
                ValidAbs = (Sel->Cond == IR::CondClass::SGT || Sel->Cond == IR::CondClass::SGE);
              }
            } else if (TrueIsX) {
              if (ZeroOnRight) {
                ValidAbs = (Sel->Cond == IR::CondClass::SGT || Sel->Cond == IR::CondClass::SGE);
              } else {
                ValidAbs = (Sel->Cond == IR::CondClass::SLT || Sel->Cond == IR::CondClass::SLE);
              }
            }
            if (ValidAbs) {
              const IR::OrderedNodeWrapper NegW = TrueIsNeg ? Sel->TrueVal : Sel->FalseVal;
              IREmit->SetWriteCursorBefore(Node);
              auto AbsOp = XW.IsPointer()
                  ? IREmit->_WasmAbs(H->Size, CurrentIR.GetNode(XW))
                  : IREmit->_WasmAbs(H->Size, XW);
              IREmit->ReplaceUsesWithAfter(Node, AbsOp.Node, Node);
              CurrentIR = IREmit->ViewIR();
              DeadFoldOps.push_back(Node);
              if (NegW.IsPointer()) {
                IR::Ref NegNode = CurrentIR.GetNode(NegW);
                if (CurrentIR.GetOp<IR::IROp_Header>(NegNode)->Op != IR::OP_SUBWITHFLAGS &&
                    NegNode->GetUses() == 0) {
                  DeadFoldOps.push_back(NegNode);
                }
              }
            }
          }
        }
      }
    } else if (H->Op == IR::OP_CONDJUMP) {
      auto* Jump = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
      if (!Jump->FromNZCV &&
          (Jump->Cond == IR::CondClass::EQ || Jump->Cond == IR::CondClass::NEQ) &&
          (Jump->CompareSize == IR::OpSize::i32Bit || Jump->CompareSize == IR::OpSize::i64Bit) &&
          Jump->Cmp1.IsPointer() && Jump->Cmp2.IsPointer()) {
        auto ReadFoldConst = [&](IR::Ref R, uint64_t& Out) -> bool {
          const auto* RH = CurrentIR.GetOp<IR::IROp_Header>(R);
          if (RH->Op == IR::OP_CONSTANT) {
            Out = CurrentIR.GetOp<IR::IROp_Constant>(R)->Constant;
            return true;
          }
          if (RH->Op == IR::OP_INLINECONSTANT) {
            Out = CurrentIR.GetOp<IR::IROp_InlineConstant>(R)->Constant;
            return true;
          }
          return false;
        };
        auto TryFoldAndZero = [&](IR::OrderedNodeWrapper AndWrap, IR::OrderedNodeWrapper ZeroWrap) -> bool {
          uint64_t ZeroVal = 0;
          if (!ReadFoldConst(CurrentIR.GetNode(ZeroWrap), ZeroVal) || ZeroVal != 0) {
            return false;
          }
          IR::Ref AndRef = CurrentIR.GetNode(AndWrap);
          const auto* AndH = CurrentIR.GetOp<IR::IROp_Header>(AndRef);
          if (AndH->Op != IR::OP_AND || AndH->Size != Jump->CompareSize || AndRef->GetUses() != 1) {
            return false;
          }
          const auto* AndOp = CurrentIR.GetOp<IR::IROp_And>(AndRef);
          if (!AndOp->Src1.IsPointer() || !AndOp->Src2.IsPointer()) {
            return false;
          }
          const IR::Ref Src1Ref = CurrentIR.GetNode(AndOp->Src1);
          const IR::Ref Src2Ref = CurrentIR.GetNode(AndOp->Src2);
          uint64_t Src1Val = 0, Src2Val = 0;
          const bool Src1IsConst = ReadFoldConst(Src1Ref, Src1Val);
          const bool Src2IsConst = ReadFoldConst(Src2Ref, Src2Val);
          const bool IsEq = (Jump->Cond == IR::CondClass::EQ);
          const bool Is32Bit = (Jump->CompareSize == IR::OpSize::i32Bit);
          return TryFoldAndZeroBitTest(
              IsEq, Is32Bit,
              Src1IsConst, Src1Val,
              Src2IsConst, Src2Val,
              [&](bool ValueIsSrc2) {
                IREmit->ReplaceNodeArgument(Node, 0, ValueIsSrc2 ? Src2Ref : Src1Ref);
              },
              [&](uint64_t BitIndex) {
                IREmit->SetWriteCursorBefore(Node);
                auto BitNode = IREmit->_InlineConstant(BitIndex);
                IREmit->ReplaceNodeArgument(Node, 1, BitNode.Node);
              },
              [&](bool UseTstZ) {
                CurrentIR = IREmit->ViewIR();
                CurrentIR.GetOp<IR::IROp_CondJump>(Node)->Cond =
                    UseTstZ ? IR::CondClass::TSTZ : IR::CondClass::TSTNZ;
              },
              [&]() {
                DeadFoldOps.push_back(AndRef);
              });
        };
        TryFoldAndZero(Jump->Cmp1, Jump->Cmp2) || TryFoldAndZero(Jump->Cmp2, Jump->Cmp1);
      }
    } else if (H->Op == IR::OP_SUB &&
               (H->Size == IR::OpSize::i32Bit || H->Size == IR::OpSize::i64Bit)) {
      const auto* SubOp = CurrentIR.GetOp<IR::IROp_Sub>(Node);
      if (SubOp->Src1.IsPointer() && SubOp->Src2.IsPointer()) {
        IR::Ref LeftRef = CurrentIR.GetNode(SubOp->Src1);
        IR::Ref SignRef = CurrentIR.GetNode(SubOp->Src2);
        const auto* LeftH = CurrentIR.GetOp<IR::IROp_Header>(LeftRef);
        const auto* SignH = CurrentIR.GetOp<IR::IROp_Header>(SignRef);
        if (LeftH->Op == IR::OP_SELECT && SignH->Op == IR::OP_SELECT &&
            LeftH->Size == H->Size && SignH->Size == H->Size) {
          auto ClassifyOneZeroSelect = [&](IR::Ref SelRef, IR::OrderedNodeWrapper& OutA, IR::OrderedNodeWrapper& OutB,
                                           bool& OutIsGT, bool& OutIsSigned, IR::OpSize& OutCmpSize) -> bool {
            const auto* Sel = CurrentIR.GetOp<IR::IROp_Select>(SelRef);
            if ((Sel->CompareSize != IR::OpSize::i32Bit && Sel->CompareSize != IR::OpSize::i64Bit) ||
                !Sel->TrueVal.IsPointer() || !Sel->FalseVal.IsPointer() ||
                Sel->Cmp1.IsInvalid() || Sel->Cmp2.IsInvalid()) {
              return false;
            }
            uint64_t TrueC = 0, FalseC = 0;
            auto ReadConst = [&](IR::Ref R, uint64_t& Out) -> bool {
              const auto* RH = CurrentIR.GetOp<IR::IROp_Header>(R);
              if (RH->Op == IR::OP_CONSTANT) {
                Out = CurrentIR.GetOp<IR::IROp_Constant>(R)->Constant;
                return true;
              }
              if (RH->Op == IR::OP_INLINECONSTANT) {
                Out = CurrentIR.GetOp<IR::IROp_InlineConstant>(R)->Constant;
                return true;
              }
              return false;
            };
            if (!ReadConst(CurrentIR.GetNode(Sel->TrueVal), TrueC) ||
                !ReadConst(CurrentIR.GetNode(Sel->FalseVal), FalseC)) {
              return false;
            }
            IR::CondClass Cond = Sel->Cond;
            if (TrueC == 1 && FalseC == 0) {
              // Keep Cond as-is.
            } else if (TrueC == 0 && FalseC == 1) {
              switch (Cond) {
              case IR::CondClass::SLE: Cond = IR::CondClass::SGT; break;
              case IR::CondClass::SGE: Cond = IR::CondClass::SLT; break;
              case IR::CondClass::ULE: Cond = IR::CondClass::UGT; break;
              case IR::CondClass::UGE: Cond = IR::CondClass::ULT; break;
              case IR::CondClass::SGT: Cond = IR::CondClass::SLE; break;
              case IR::CondClass::SLT: Cond = IR::CondClass::SGE; break;
              case IR::CondClass::UGT: Cond = IR::CondClass::ULE; break;
              case IR::CondClass::ULT: Cond = IR::CondClass::UGE; break;
              default: return false;
              }
            } else {
              return false;
            }
            switch (Cond) {
            case IR::CondClass::SGT: OutIsGT = true; OutIsSigned = true; break;
            case IR::CondClass::SLT: OutIsGT = false; OutIsSigned = true; break;
            case IR::CondClass::UGT: OutIsGT = true; OutIsSigned = false; break;
            case IR::CondClass::ULT: OutIsGT = false; OutIsSigned = false; break;
            default: return false;
            }
            OutA = Sel->Cmp1;
            OutB = Sel->Cmp2;
            OutCmpSize = Sel->CompareSize;
            return true;
          };

          IR::OrderedNodeWrapper A1 {}, B1 {}, A2 {}, B2 {};
          bool Gt1 = false, Sig1 = false, Gt2 = false, Sig2 = false;
          IR::OpSize Cmp1 = IR::OpSize::i32Bit, Cmp2 = IR::OpSize::i32Bit;
          if (ClassifyOneZeroSelect(LeftRef, A1, B1, Gt1, Sig1, Cmp1) &&
              ClassifyOneZeroSelect(SignRef, A2, B2, Gt2, Sig2, Cmp2) &&
              Sig1 == Sig2 && Cmp1 == Cmp2) {
            bool Match = false;
            bool Gt2Eff = Gt2;
            if (A2.NodeOffset == A1.NodeOffset && B2.NodeOffset == B1.NodeOffset) {
              Match = true;
            } else if (A2.NodeOffset == B1.NodeOffset && B2.NodeOffset == A1.NodeOffset) {
              Match = true;
              Gt2Eff = !Gt2;
            }
            if (Match && Gt1 != Gt2Eff) {
              IREmit->SetWriteCursorBefore(Node);
              if (A1.IsPointer()) CurrentIR.GetNode(A1)->AddUse();
              if (B1.IsPointer()) CurrentIR.GetNode(B1)->AddUse();
              auto ThreeWay = Gt1
                  ? IREmit->_WasmThreeWayCmp(H->Size, A1, B1, Cmp1, Sig1)
                  : IREmit->_WasmThreeWayCmp(H->Size, B1, A1, Cmp1, Sig1);
              IREmit->ReplaceUsesWithAfter(Node, ThreeWay.Node, Node);
              CurrentIR = IREmit->ViewIR();
              DeadFoldOps.push_back(Node);
              DeadFoldOps.push_back(LeftRef);
              DeadFoldOps.push_back(SignRef);
              continue;
            }
          }
        }
        const bool SizeCompatLeft = (LeftH->Size == H->Size) ||
            (H->Size == IR::OpSize::i32Bit && LeftH->Size == IR::OpSize::i64Bit);
        // Z3-w311: i64 OP_ASHR(x, 31) leaks x[62:32] into bits [31:1] of the
        // low-32 mask; require SignH->Size == H->Size for OP_ASHR (OP_SBFE(1,31) is safe).
        const bool SizeCompatSign = (SignH->Size == H->Size) ||
            (SignH->Op == IR::OP_SBFE && H->Size == IR::OpSize::i32Bit && SignH->Size == IR::OpSize::i64Bit);
        if (LeftH->Op == IR::OP_XOR && SizeCompatLeft && LeftRef->GetUses() == 1 &&
            SizeCompatSign && (SignH->Op == IR::OP_ASHR || SignH->Op == IR::OP_SBFE)) {
          auto UnwrapBfe32W = [&](IR::OrderedNodeWrapper W) -> IR::OrderedNodeWrapper {
            if (H->Size == IR::OpSize::i32Bit && W.IsPointer()) {
              IR::Ref R = CurrentIR.GetNode(W);
              if (CurrentIR.GetOp<IR::IROp_Header>(R)->Op == IR::OP_BFE) {
                const auto* B = CurrentIR.GetOp<IR::IROp_Bfe>(R);
                if (B->Width == 32 && B->lsb == 0 && !B->Src.IsInvalid()) {
                  return B->Src;
                }
              }
            }
            return W;
          };
          const uint64_t ExpectedShift = (H->Size == IR::OpSize::i32Bit) ? 31ULL : 63ULL;
          IR::OrderedNodeWrapper XW {};
          if (SignH->Op == IR::OP_ASHR) {
            const auto* AshrOp = CurrentIR.GetOp<IR::IROp_Ashr>(SignRef);
            uint64_t ShiftAmt = 0;
            bool HasShift = false;
            if (AshrOp->Src2.IsPointer()) {
              const IR::Ref ShC = CurrentIR.GetNode(AshrOp->Src2);
              const auto* ShCH = CurrentIR.GetOp<IR::IROp_Header>(ShC);
              if (ShCH->Op == IR::OP_CONSTANT) {
                ShiftAmt = CurrentIR.GetOp<IR::IROp_Constant>(ShC)->Constant;
                HasShift = true;
              } else if (ShCH->Op == IR::OP_INLINECONSTANT) {
                ShiftAmt = CurrentIR.GetOp<IR::IROp_InlineConstant>(ShC)->Constant;
                HasShift = true;
              }
            }
            if (HasShift && ShiftAmt == ExpectedShift && !AshrOp->Src1.IsInvalid()) {
              XW = UnwrapBfe32W(AshrOp->Src1);
            }
          } else {
            const auto* SbfeOp = CurrentIR.GetOp<IR::IROp_Sbfe>(SignRef);
            if (SbfeOp->Width == 1 && SbfeOp->lsb == ExpectedShift && !SbfeOp->Src.IsInvalid()) {
              XW = UnwrapBfe32W(SbfeOp->Src);
            }
          }
          if (!XW.IsInvalid()) {
            const auto* XorOp = CurrentIR.GetOp<IR::IROp_Xor>(LeftRef);
            if (!XorOp->Src1.IsInvalid() && !XorOp->Src2.IsInvalid()) {
              const IR::OrderedNodeWrapper X1 = UnwrapBfe32W(XorOp->Src1);
              const IR::OrderedNodeWrapper X2 = UnwrapBfe32W(XorOp->Src2);
              const bool MatchLeft =
                  (X1.NodeOffset == XW.NodeOffset && XorOp->Src2.IsPointer() && CurrentIR.GetNode(XorOp->Src2) == SignRef);
              const bool MatchRight =
                  (X2.NodeOffset == XW.NodeOffset && XorOp->Src1.IsPointer() && CurrentIR.GetNode(XorOp->Src1) == SignRef);
              if (MatchLeft || MatchRight) {
                IREmit->SetWriteCursorBefore(Node);
                auto AbsOp = XW.IsPointer()
                    ? IREmit->_WasmAbs(H->Size, CurrentIR.GetNode(XW))
                    : IREmit->_WasmAbs(H->Size, XW);
                IREmit->ReplaceUsesWithAfter(Node, AbsOp.Node, Node);
                CurrentIR = IREmit->ViewIR();
                DeadFoldOps.push_back(Node);
                DeadFoldOps.push_back(LeftRef);
              }
            }
          }
        }
      }
    }
  }
  for (IR::Ref Dead : DeadFoldOps) {
    if (Dead->GetUses() == 0) {
      IREmit->Remove(Dead);
    }
  }
}
} // namespace FEXCore::CPU::Wasm64
