// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/IR/IREmitter.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Core/CoreState.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FEXCore::CPU::Wasm64 {
namespace {
thread_local bool PreserveGuestBoundaryFlags = false;
thread_local IR::IREmitter* Stage2BoundaryLivenessEmitter = nullptr;
thread_local std::vector<IR::Ref> Stage2BoundaryFlagLivenessNodes;
thread_local std::vector<IR::Ref> Stage2BoundaryGprLivenessNodes;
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
  case IR::OP_LOADMEM:
  case IR::OP_STOREMEM:
    return true;
  case IR::OP_NEG:
    return CurrentIR.GetOp<IR::IROp_Neg>(Node)->Cond == IR::CondClass::AL;
  case IR::OP_STORECONTEXT: {
    const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
    const uint32_t Off = Store->Offset;
    const uint32_t FlagsStart = offsetof(FEXCore::Core::CPUState, flags[0]);
    const uint32_t FlagsEnd = FlagsStart + sizeof(FEXCore::Core::CPUState::flags);
    const uint32_t PfOff = offsetof(FEXCore::Core::CPUState, pf_raw);
    const uint32_t AfOff = offsetof(FEXCore::Core::CPUState, af_raw);
    return (Off >= FlagsEnd || Off + 16 <= FlagsStart) && Off != PfOff && Off != AfOff;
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
  std::vector<Candidate> Candidates;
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
bool IsNZCVReaderOp(const IR::IRListView& CurrentIR, const IR::IROp_Header* Header) {
  switch (Header->Op) {
  case IR::OP_CONDJUMP:
    return reinterpret_cast<const IR::IROp_CondJump*>(Header)->FromNZCV;
  case IR::OP_NZCVSELECT:
  case IR::OP_NZCVSELECTINCREMENT:
  case IR::OP_NZCVSELECTV:
  case IR::OP_LOADNZCV:
  case IR::OP_ADCWITHFLAGS:
  case IR::OP_SBBWITHFLAGS:
  case IR::OP_ADC:
  case IR::OP_SBB:
  case IR::OP_ADCZERO:
  case IR::OP_ADCZEROWITHFLAGS:
  case IR::OP_ADCNZCV:
  case IR::OP_SBBNZCV:
  case IR::OP_RMIFNZCV:
  case IR::OP_AXFLAG:
  case IR::OP_CARRYINVERT:
  case IR::OP_LOADMEM:
  case IR::OP_LOADMEMPAIR:
  case IR::OP_LOADMEMTSO:
  case IR::OP_WASMLOADMEM:
  case IR::OP_WASMLOADMEMTSO:
  // H2-w356: Mirror H2-w338 RFCE OP_STOREMEM* #PF barrier in pre-RA
  // NormalizeWasmDeadFlagALU / NormalizeWasmFlagSelects so a store that can
  // fault (e.g. RO #PF) preserves preceding NZCV (OP_TESTNZ / OP_SUBNZCV /
  // OP_*WITHFLAGS) instead of letting a later writer kill it.
  case IR::OP_STOREMEM:
  case IR::OP_STOREMEMPAIR:
  case IR::OP_STOREMEMTSO:
  // H2-w357: Mirror IRCompiler.cpp:14367-14383 faulting stack, vector, and
  // cacheline ops so pre-RA NormalizeWasmDeadFlagALU / NormalizeWasmFlagSelects
  // never drop or downgrade preceding NZCV across a faulting access.
  case IR::OP_PUSH:
  case IR::OP_POP:
  case IR::OP_PUSHTWO:
  case IR::OP_POPTWO:
  case IR::OP_VLOADVECTORELEMENT:
  case IR::OP_VSTOREVECTORELEMENT:
  case IR::OP_VLOADNONTEMPORAL:
  case IR::OP_VSTORENONTEMPORAL:
  case IR::OP_VSTORENONTEMPORALPAIR:
  case IR::OP_VLOADVECTORMASKED:
  case IR::OP_WASMLOADVECTORMASKED:
  case IR::OP_VSTOREVECTORMASKED:
  case IR::OP_VLOADVECTORGATHERMASKED:
  case IR::OP_VLOADVECTORGATHERMASKEDQPS:
  case IR::OP_CACHELINEZERO:
  case IR::OP_CACHELINECLEAR:
  case IR::OP_CACHELINECLEAN:
  case IR::OP_ATOMICSWAP:
  case IR::OP_ATOMICFETCHADD:
  case IR::OP_ATOMICFETCHSUB:
  case IR::OP_ATOMICFETCHAND:
  case IR::OP_ATOMICFETCHCLR:
  case IR::OP_ATOMICFETCHOR:
  case IR::OP_ATOMICFETCHXOR:
  case IR::OP_ATOMICFETCHNEG:
  case IR::OP_CAS:
  case IR::OP_CASPAIR:
  // H2-w361: Remaining faulting/trapping/syscall/bulk-mem/context-escape ops
  // mirroring IRCompiler.cpp:14450-14520 so pre-RA NormalizeWasmDeadFlagALU
  // and NormalizeWasmFlagSelects never drop NZCV across them.
  case IR::OP_MEMSET:
  case IR::OP_MEMCPY:
  case IR::OP_WASMREPMEMSET32:
  case IR::OP_WASMREPMEMCPY32:
  case IR::OP_DIV:
  case IR::OP_UDIV:
  case IR::OP_RMWHANDLE:
  case IR::OP_BREAK:
  case IR::OP_SYSCALL:
  case IR::OP_WASMSYSCALL:
  case IR::OP_CPUID:
  case IR::OP_THUNK:
  case IR::OP_CALLBACKRETURN:
  case IR::OP_WASMCHECKALIGNMENT:
  case IR::OP_WASMCHECKXSTATE:
  case IR::OP_WASMCHECKX87PENDINGINVALID:
  case IR::OP_WASMX87WAIT:
  case IR::OP_WASMCHECKMXCSR:
  case IR::OP_LOADCONTEXTINDEXED:
  case IR::OP_STORECONTEXTINDEXED:
  case IR::OP_CONTEXTCLEAR:
    return true;
  case IR::OP_NEG:
    return reinterpret_cast<const IR::IROp_Neg*>(Header)->Cond != IR::CondClass::AL;
  default:
    return false;
  }
}

bool IsUnconditionalNZCVWriterOp(IR::IROps Op) {
  switch (Op) {
  case IR::OP_ADDWITHFLAGS:
  case IR::OP_SUBWITHFLAGS:
  case IR::OP_ADDNZCV:
  case IR::OP_SUBNZCV:
  case IR::OP_TESTNZ:
  case IR::OP_TESTZ:
  case IR::OP_ANDWITHFLAGS:
  case IR::OP_STORENZCV:
    return true;
  default:
    return false;
  }
}
} // namespace

void SetPreserveGuestBoundaryFlags(bool Enabled) noexcept {
  PreserveGuestBoundaryFlags = Enabled;
}

namespace {
bool IsStage2GuestMemoryWriter(IR::IROps Op) noexcept {
  switch (Op) {
  case IR::OP_STOREMEM:
  case IR::OP_STOREMEMPAIR:
  case IR::OP_STOREMEMTSO:
  case IR::OP_VSTOREVECTORELEMENT:
  case IR::OP_VSTORENONTEMPORAL:
  case IR::OP_VSTORENONTEMPORALPAIR:
  case IR::OP_VSTOREVECTORMASKED:
  case IR::OP_MEMSET:
  case IR::OP_MEMCPY:
  case IR::OP_WASMREPMEMSET32:
  case IR::OP_WASMREPMEMCPY32:
  case IR::OP_PUSH:
  case IR::OP_PUSHTWO:
  case IR::OP_CACHELINEZERO:
  case IR::OP_CACHELINECLEAR:
  case IR::OP_CACHELINECLEAN:
  case IR::OP_ATOMICSWAP:
  case IR::OP_ATOMICFETCHADD:
  case IR::OP_ATOMICFETCHSUB:
  case IR::OP_ATOMICFETCHAND:
  case IR::OP_ATOMICFETCHCLR:
  case IR::OP_ATOMICFETCHOR:
  case IR::OP_ATOMICFETCHXOR:
  case IR::OP_ATOMICFETCHNEG:
  case IR::OP_CAS:
  case IR::OP_CASPAIR:
  case IR::OP_RMWHANDLE:
    return true;
  default:
    return false;
  }
}

bool IsStage2FlagWriter(IR::IROps Op) noexcept {
  switch (Op) {
  case IR::OP_ADDWITHFLAGS:
  case IR::OP_SUBWITHFLAGS:
  case IR::OP_ADCWITHFLAGS:
  case IR::OP_ADCZEROWITHFLAGS:
  case IR::OP_SBBWITHFLAGS:
  case IR::OP_SHIFTFLAGS:
  case IR::OP_ROTATEFLAGS:
  case IR::OP_ADDNZCV:
  case IR::OP_SUBNZCV:
  case IR::OP_TESTNZ:
  case IR::OP_TESTZ:
  case IR::OP_ANDWITHFLAGS:
  case IR::OP_STORENZCV:
  case IR::OP_FCMP:
  case IR::OP_AXFLAG:
  case IR::OP_CMPPAIRZ:
  case IR::OP_CARRYINVERT:
  case IR::OP_SETSMALLNZV:
  case IR::OP_ADCNZCV:
  case IR::OP_SBBNZCV:
  case IR::OP_CONDSUBNZCV:
  case IR::OP_CONDADDNZCV:
  case IR::OP_RMIFNZCV:
  case IR::OP_STOREPF:
  case IR::OP_STOREAF:
  case IR::OP_RDRAND:
    return true;
  default:
    return false;
  }
}
} // namespace

void PrepareWasmStage2FlagLiveness(IR::IREmitter* IREmit) {
  if (!PreserveGuestBoundaryFlags || !IREmit) {
    return;
  }
  // GuestIRCompiler seeds this before PassManager::Run, and the pass manager
  // invokes a normalizer that reaches this function again. Keep the first
  // set of snapshots alive rather than replacing its ownership list.
  if (Stage2BoundaryLivenessEmitter == IREmit) {
    return;
  }
  Stage2BoundaryLivenessEmitter = IREmit;

  auto CurrentIR = IREmit->ViewIR();
  std::vector<IR::Ref> Boundaries;
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    bool SawGuestWriter = false;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      if (Header->Op == IR::OP_GUESTOPCODE) {
        if (SawGuestWriter) {
          Boundaries.push_back(Node);
        }
        SawGuestWriter = false;
        continue;
      }

      if (IsStage2GuestMemoryWriter(Header->Op)) {
        SawGuestWriter = true;
        // Preserve the flags from the preceding instruction for a rejected
        // pre-store barrier. This use is placed at the writer itself, after
        // the guest marker and before any memory effect.
        Boundaries.push_back(Node);
        continue;
      }

      if (SawGuestWriter && IsStage2FlagWriter(Header->Op)) {
        // Make every flag definition from the potentially committing guest
        // instruction visible to FEX's dead-flag pass before a later guest
        // instruction can overwrite it. The sink is removed before Wasm RA.
        const auto Next = Node->Header.Next;
        if (!Next.IsInvalid()) {
          Boundaries.push_back(CurrentIR.GetNode(Next));
        }
      }

      if (SawGuestWriter &&
          (Header->Op == IR::OP_JUMP || Header->Op == IR::OP_CONDJUMP ||
           Header->Op == IR::OP_EXITFUNCTION || Header->Op == IR::OP_ENDBLOCK)) {
        Boundaries.push_back(Node);
        SawGuestWriter = false;
      }
    }
  }
  if (Boundaries.empty()) {
    return;
  }
  const IR::Ref SavedWriteCursor = IREmit->GetWriteCursor();

  // Snapshot the actual guest GPR values before any instruction-local
  // constants can be coalesced into GPRFixed by RA. At each guarded writer,
  // keep the last architectural value live: entry value unless an earlier
  // StoreRegister updated that guest register. This prevents a temporary
  // immediate (such as ADD's 1) from replacing RDX before a committed exit.
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    std::vector<IR::Ref> Nodes;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      (void)Header;
      Nodes.push_back(Node);
    }
    if (Nodes.empty()) {
      continue;
    }

    std::vector<IR::Ref> CurrentGuestGPRs(16);
    const auto* FirstHeader = CurrentIR.GetOp<IR::IROp_Header>(Nodes.front());
    IR::Ref FirstAfterBlock = Nodes.front();
    if (FirstHeader->Op == IR::OP_BEGINBLOCK && Nodes.size() > 1) {
      FirstAfterBlock = Nodes[1];
    }
    IREmit->SetWriteCursorBefore(FirstAfterBlock);
    for (uint32_t Register = 0; Register < CurrentGuestGPRs.size(); ++Register) {
      CurrentGuestGPRs[Register] = IREmit->_LoadRegister(
          Register, IR::RegClass::GPR, IR::OpSize::i64Bit).Node;
      Stage2BoundaryGprLivenessNodes.push_back(CurrentGuestGPRs[Register]);
    }

    for (IR::Ref Node : Nodes) {
      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      if (IsStage2GuestMemoryWriter(Header->Op)) {
        IREmit->SetWriteCursorBefore(Node);
        for (IR::Ref Value : CurrentGuestGPRs) {
          auto SinkAddress = IREmit->_Constant(0);
          SinkAddress.first->Header.Size = IR::OpSize::i64Bit;
          const IR::Ref Sink = IREmit->_StoreMemGPR(
              IR::OpSize::i64Bit, SinkAddress.Node, Value, IR::OpSize::i8Bit).Node;
          Stage2BoundaryGprLivenessNodes.push_back(Sink);
          Stage2BoundaryGprLivenessNodes.push_back(SinkAddress.Node);
        }
      } else if (Header->Op == IR::OP_STOREREGISTER) {
        const IR::PhysicalRegister Dest(Node);
        const auto Next = Node->Header.Next;
        if (Dest.AsRegClass() == IR::RegClass::GPRFixed && Dest.Reg < CurrentGuestGPRs.size() &&
            !Next.IsInvalid()) {
          // Read the newly committed architectural value immediately after
          // StoreRegister. Keeping this SSA value alive protects it from a
          // later temporary assignment to the same fixed guest register.
          IREmit->SetWriteCursorBefore(CurrentIR.GetNode(Next));
          CurrentGuestGPRs[Dest.Reg] = IREmit->_LoadRegister(
              Dest.Reg, IR::RegClass::GPR, IR::OpSize::i64Bit).Node;
          Stage2BoundaryGprLivenessNodes.push_back(CurrentGuestGPRs[Dest.Reg]);
        }
      }
    }
  }

  for (IR::Ref Boundary : Boundaries) {
    IREmit->SetWriteCursorBefore(Boundary);
    // These temporary side-effect sinks make the prior architectural flags
    // visible to FEX's dead-flag pass. They are removed before RA; the
    // separately tracked GPR sinks stay live through RA.
    auto AddFlagSink = [&](IR::Ref Value) {
      auto SinkAddress = IREmit->_Constant(0);
      SinkAddress.first->Header.Size = IR::OpSize::i64Bit;
      const IR::Ref Sink = IREmit->_StoreMemGPR(
          IR::OpSize::i64Bit, SinkAddress.Node, Value, IR::OpSize::i8Bit).Node;
      Stage2BoundaryFlagLivenessNodes.push_back(Sink);
      Stage2BoundaryFlagLivenessNodes.push_back(SinkAddress.Node);
      Stage2BoundaryFlagLivenessNodes.push_back(Value);
    };
    AddFlagSink(IREmit->_LoadNZCV().Node);
    AddFlagSink(IREmit->_LoadPF(IR::OpSize::i64Bit).Node);
    AddFlagSink(IREmit->_LoadAF(IR::OpSize::i64Bit).Node);
  }
  IREmit->SetWriteCursor(SavedWriteCursor);
}

void RemoveWasmStage2FlagLiveness(IR::IREmitter* IREmit) {
  if (!IREmit) {
    Stage2BoundaryFlagLivenessNodes.clear();
    return;
  }
  for (IR::Ref Node : Stage2BoundaryFlagLivenessNodes) {
    IREmit->Remove(Node);
  }
  Stage2BoundaryFlagLivenessNodes.clear();
}

void RemoveWasmStage2GprLiveness(IR::IREmitter* IREmit) {
  if (!IREmit) {
    Stage2BoundaryGprLivenessNodes.clear();
    Stage2BoundaryLivenessEmitter = nullptr;
    return;
  }
  // Allocation may already unlink values that became redundant. Select only
  // liveness nodes still present in the post-RA list; unlinking a stale Ref a
  // second time would corrupt the emitter's block chain.
  std::unordered_map<IR::Ref, bool> PendingNodes;
  for (IR::Ref Node : Stage2BoundaryGprLivenessNodes) {
    PendingNodes.emplace(Node, true);
  }
  std::vector<IR::Ref> LiveNodes;
  const auto CurrentIR = IREmit->ViewIR();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      (void)Header;
      if (PendingNodes.erase(Node) != 0) {
        LiveNodes.push_back(Node);
      }
    }
  }
  for (IR::Ref Node : LiveNodes) {
    // These nodes deliberately remain through register allocation. Their
    // operands have post-RA physical encodings, so only unlink the temporary
    // side-effect sinks; Remove() would interpret those encodings as SSA refs.
    IREmit->RemovePostRA(Node);
  }
  Stage2BoundaryGprLivenessNodes.clear();
  Stage2BoundaryLivenessEmitter = nullptr;
}

void NormalizeWasmDeadFlagALU(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  thread_local std::vector<IR::Ref> Nodes;
  Nodes.clear();
  thread_local std::vector<IR::Ref> ToRemove;
  ToRemove.clear();

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      Nodes.push_back(Node);
    }
    bool NZCVDeadAfter = false;
    bool SawStoreMemTSOInInsn = false;
    for (size_t I = Nodes.size(); I-- > 0;) {
      IR::Ref Node = Nodes[I];
      auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Node);
      if (Header->Op == IR::OP_GUESTOPCODE) {
        if (PreserveGuestBoundaryFlags) {
          NZCVDeadAfter = false;
        }
        if (SawStoreMemTSOInInsn) {
          // H2-w356: Standalone OP_STOREMEMTSO (not paired with an
          // OP_WASMLOADMEMTSO in the same guest instruction) can fault and
          // must preserve prior NZCV.
          SawStoreMemTSOInInsn = false;
          NZCVDeadAfter = false;
        }
        continue;
      }
      if (Header->Op == IR::OP_STOREMEMTSO) {
        SawStoreMemTSOInInsn = true;
        continue;
      }
      if (Header->Op == IR::OP_WASMLOADMEMTSO && SawStoreMemTSOInInsn) {
        SawStoreMemTSOInInsn = false;
        NZCVDeadAfter = false;
        continue;
      }
      if (Header->Op == IR::OP_CONDJUMP) {
        const auto* CJ = CurrentIR.GetOp<IR::IROp_CondJump>(Node);
        if (CJ->FromNZCV) {
          NZCVDeadAfter = false;
        }
        continue;
      }
      if (NZCVDeadAfter && Header->Op == IR::OP_CARRYINVERT && Node->GetUses() == 0) {
        ToRemove.push_back(Node);
        continue;
      }
      if (IsNZCVReaderOp(CurrentIR, Header)) {
        NZCVDeadAfter = false;
        continue;
      }
      if (NZCVDeadAfter) {
        if (Header->Op == IR::OP_ADDWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          Header->Op = IR::OP_ADD;
          continue;
        }
        if (Header->Op == IR::OP_SUBWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          Header->Op = IR::OP_SUB;
          continue;
        }
        if (Header->Op == IR::OP_ANDWITHFLAGS &&
            (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
          static_assert(sizeof(IR::IROp_AndWithFlags) == sizeof(IR::IROp_And));
          static_assert(offsetof(IR::IROp_AndWithFlags, Src1) == offsetof(IR::IROp_And, Src1));
          static_assert(offsetof(IR::IROp_AndWithFlags, Src2) == offsetof(IR::IROp_And, Src2));
          Header->Op = IR::OP_AND;
          continue;
        }
        if ((Header->Op == IR::OP_SUBNZCV || Header->Op == IR::OP_ADDNZCV ||
             Header->Op == IR::OP_TESTNZ || Header->Op == IR::OP_TESTZ ||
             Header->Op == IR::OP_CARRYINVERT) &&
            Node->GetUses() == 0) {
          ToRemove.push_back(Node);
          continue;
        }
      }
      if (IsUnconditionalNZCVWriterOp(Header->Op)) {
        NZCVDeadAfter = true;
      }
    }
  }

  for (IR::Ref Node : ToRemove) {
    IREmit->Remove(Node);
  }
}

void NormalizeWasmFlagSelects(IR::IREmitter* IREmit) {
  auto CurrentIR = IREmit->ViewIR();
  struct RewriteItem {
    IR::Ref SubNode;
    IR::Ref CarryInvertNode {nullptr};
    std::vector<IR::Ref> SelNodes;
    bool RemoveSub;
  };
  std::vector<RewriteItem> Rewrites;
  thread_local std::vector<IR::Ref> Nodes;
  Nodes.clear();

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    Nodes.clear();
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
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
      std::vector<IR::Ref> SelNodes;
      IR::Ref CarryInvertNode = nullptr;
      bool DeadAfter = false;
      for (size_t J = I + 1; J < Nodes.size(); ++J) {
        const auto* H = CurrentIR.GetOp<IR::IROp_Header>(Nodes[J]);
        if (PreserveGuestBoundaryFlags && H->Op == IR::OP_GUESTOPCODE) {
          break;
        }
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
          if (Store->Offset == offsetof(FEXCore::Core::CPUState, pf_raw) ||
              Store->Offset == offsetof(FEXCore::Core::CPUState, af_raw)) {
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
            SelNodes.push_back(Nodes[J]);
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
        if (!IsFlagNeutralGap(CurrentIR, Nodes[J]) && H->Op != IR::OP_CONSTANT && H->Op != IR::OP_INLINECONSTANT &&
            H->Op != IR::OP_LOADREGISTER && H->Op != IR::OP_LOADCONTEXT &&
            H->Op != IR::OP_BFE && H->Op != IR::OP_SBFE &&
            H->Op != IR::OP_ADD && H->Op != IR::OP_SUB &&
            H->Op != IR::OP_AND && H->Op != IR::OP_OR && H->Op != IR::OP_XOR &&
            H->Op != IR::OP_ADDSHIFT && H->Op != IR::OP_SUBSHIFT &&
            H->Op != IR::OP_LSHL && H->Op != IR::OP_LSHR && H->Op != IR::OP_ASHR &&
            H->Op != IR::OP_NOT && H->Op != IR::OP_COPY && H->Op != IR::OP_MUL &&
            H->Op != IR::OP_WASMMADD && H->Op != IR::OP_WASMADDRSCALEADD &&
            H->Op != IR::OP_WASMBITFIELDANDSHIFT && H->Op != IR::OP_WASMROTXOR &&
            H->Op != IR::OP_WASMXORMUL &&
            H->Op != IR::OP_WASMMASKALU &&
            H->Op != IR::OP_WASMSHIFTALU && H->Op != IR::OP_WASMBITSELECT && H->Op != IR::OP_WASMEXTENDALU && H->Op != IR::OP_WASMMINMAX && H->Op != IR::OP_WASMABS && H->Op != IR::OP_WASMTHREEWAYCMP && H->Op != IR::OP_WASMFLOATMULADD &&
            H->Op != IR::OP_WASMVECTORFLOATMULADD && H->Op != IR::OP_PARITY) {
          break;
        }
      }
      if (!SelNodes.empty()) {
        Rewrites.push_back({SubNode, CarryInvertNode, std::move(SelNodes), DeadAfter});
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
    for (IR::Ref SelNode : Item.SelNodes) {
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
  CurrentIR = IREmit->ViewIR();
  thread_local std::vector<IR::Ref> FoldNodes;
  FoldNodes.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, OpHeader] : CurrentIR.GetCode(BlockNode)) {
      if (OpHeader->Op == IR::OP_SELECT || OpHeader->Op == IR::OP_CONDJUMP || OpHeader->Op == IR::OP_SUB) {
        FoldNodes.push_back(CodeNode);
      }
    }
  }
  thread_local std::vector<IR::Ref> DeadFoldOps;
  DeadFoldOps.clear();
  for (IR::Ref Node : FoldNodes) {
    CurrentIR = IREmit->ViewIR();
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
        auto TryFoldAndZero = [&](IR::OrderedNodeWrapper AndWrap, IR::OrderedNodeWrapper ZeroWrap) -> bool {
          IR::Ref ZeroRef = CurrentIR.GetNode(ZeroWrap);
          const auto* ZeroH = CurrentIR.GetOp<IR::IROp_Header>(ZeroRef);
          if (ZeroH->Op != IR::OP_CONSTANT || CurrentIR.GetOp<IR::IROp_Constant>(ZeroRef)->Constant != 0) {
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
          Jump->Cond = (Jump->Cond == IR::CondClass::EQ) ? IR::CondClass::TSTZ : IR::CondClass::TSTNZ;
          Jump->Cmp1 = AndOp->Src1;
          Jump->Cmp2 = AndOp->Src2;
          DeadFoldOps.push_back(AndRef);
          return true;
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
              DeadFoldOps.push_back(Node);
              DeadFoldOps.push_back(LeftRef);
              DeadFoldOps.push_back(SignRef);
              continue;
            }
          }
        }
        const bool SizeCompatLeft = (LeftH->Size == H->Size) ||
            (H->Size == IR::OpSize::i32Bit && LeftH->Size == IR::OpSize::i64Bit);
        const bool SizeCompatSign = (SignH->Size == H->Size) ||
            (H->Size == IR::OpSize::i32Bit && SignH->Size == IR::OpSize::i64Bit);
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
