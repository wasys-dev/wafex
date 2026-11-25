// SPDX-License-Identifier: MIT
#include "FEXWasm/Passes.h"

#include "Interface/IR/IREmitter.h"

#include <cstddef>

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

bool IsFlagNeutralGap(IR::IROps Op) {
  switch (Op) {
  case IR::OP_STOREREGISTER:
  case IR::OP_STOREPF:
  case IR::OP_STOREAF:
  // GuestOpcode is a retained metadata marker and emits no guest operation.
  case IR::OP_GUESTOPCODE:
    return true;
  default:
    return false;
  }
}

bool IsZeroTestBranchCondition(IR::CondClass Cond) {
  return Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ;
}

bool IsSignedIntegerCompareCondition(IR::CondClass Cond) {
  return Cond == IR::CondClass::SLT || Cond == IR::CondClass::SLE || Cond == IR::CondClass::SGT || Cond == IR::CondClass::SGE;
}

bool IsNarrowCompareSize(IR::OpSize Size) {
  return Size == IR::OpSize::i8Bit || Size == IR::OpSize::i16Bit;
}

bool IsSSAOperand(IR::OrderedNodeWrapper Operand) {
  return !Operand.IsInvalid() && Operand.IsPointer();
}

void WidenNarrowCompareOperands(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::CondClass Condition,
                                IR::OpSize& CompareSize, IR::Ref& CompareLeft, IR::Ref& CompareRight) {
  const uint8_t Width = IR::OpSizeAsBits(CompareSize);
  const bool Signed = IsSignedIntegerCompareCondition(Condition);
  const auto Normalize = [&](IR::Ref Value) -> IR::Ref {
    const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(Value);
    if (Header->Op == IR::OP_CONSTANT || Header->Op == IR::OP_INLINECONSTANT) {
      const uint64_t Raw = Header->Op == IR::OP_CONSTANT
        ? CurrentIR.GetOp<IR::IROp_Constant>(Value)->Constant
        : CurrentIR.GetOp<IR::IROp_InlineConstant>(Value)->Constant;
      const uint32_t Modulus = uint32_t {1} << Width;
      const uint32_t LowBits = Raw & (Modulus - 1);
      const int64_t Extended = Signed && (LowBits & (Modulus >> 1)) != 0
        ? static_cast<int64_t>(LowBits) - Modulus : LowBits;
      return IREmit->_InlineConstant(Extended);
    }
    if (Signed) {
      return IREmit->_Sbfe(IR::OpSize::i32Bit, Width, 0, Value);
    }
    return IREmit->_Bfe(IR::OpSize::i32Bit, Width, 0, Value);
  };

  // CMP sources may carry unrelated upper bits. The branch still compares
  // the exact guest operands after normalizing their low bits to i32.
  const bool SameOperand = CompareLeft == CompareRight;
  CompareLeft = Normalize(CompareLeft);
  CompareRight = SameOperand ? CompareLeft : Normalize(CompareRight);
  CompareSize = IR::OpSize::i32Bit;
}

bool FoldTestBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                    IR::Ref CodeNode, IR::Ref TestNode) {
  if (!IsZeroTestBranchCondition(Op->Cond)) {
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
  if (TestWidth >= 32 && !SameSSAValue) {
    TestResult = IREmit->_And(CompareSize, Src1Node, Src2Node);
  } else if (TestWidth < 32) {
    if (!SameSSAValue) {
      TestResult = IREmit->_And(IR::OpSize::i32Bit, Src1Node, Src2Node);
    }
    const uint64_t WidthMask = (uint64_t {1} << TestWidth) - 1;
    const IR::Ref Mask = IREmit->_InlineConstant(static_cast<int64_t>(WidthMask));
    TestResult = IREmit->_And(IR::OpSize::i32Bit, TestResult, Mask);
  }
  const IR::Ref Zero = IREmit->_InlineConstant(0);
  const IR::Ref LastInsertedNode = Zero;

  IREmit->SetWriteCursor(SavedWriteCursor);
  IREmit->ReplaceNodeArgument(CodeNode, 0, TestResult);
  IREmit->ReplaceNodeArgument(CodeNode, 1, Zero);
  Op->FromNZCV = false;
  Op->CompareSize = CompareSize;

  // Preserve a producer with SSA uses. Normally TestNZ/TestZ have no result,
  // but keep malformed or extended IR safe in the same way as other DCE paths.
  if (TestNode->GetUses() == 0) {
    if (SavedWriteCursor == TestNode) {
      IREmit->SetWriteCursor(LastInsertedNode);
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

bool FoldSubWithFlagsZeroBranch(IR::IREmitter* IREmit, IR::IRListView& CurrentIR, IR::IROp_CondJump* Op,
                                IR::Ref CodeNode, IR::Ref SubNode) {
  if (!IsZeroTestBranchCondition(Op->Cond)) {
    return false;
  }

  auto* SubHeader = CurrentIR.GetOp<IR::IROp_Header>(SubNode);
  if (SubHeader->Size != IR::OpSize::i32Bit && SubHeader->Size != IR::OpSize::i64Bit) {
    return false;
  }

  // Keep the live SSA result used by StoreRegister and compare that exact
  // truncated subtraction result. Only the now-dead NZCV write is removed.
  const auto SavedWriteCursor = IREmit->GetWriteCursor();
  IREmit->SetWriteCursorBefore(SubNode);
  const IR::Ref Zero = IREmit->_InlineConstant(0);
  IREmit->SetWriteCursor(SavedWriteCursor);

  IREmit->ReplaceNodeArgument(CodeNode, 0, SubNode);
  IREmit->ReplaceNodeArgument(CodeNode, 1, Zero);
  Op->FromNZCV = false;
  Op->CompareSize = SubHeader->Size;

  // The size and SSA fields are statically checked above. Preserve the result
  // node's identity and every existing use while dropping only dead flags.
  SubHeader->Op = IR::OP_SUB;
  return true;
}

bool IsConstantNode(IR::IRListView &CurrentIR, IR::Ref Node, int64_t Value) {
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
  return !Value.IsInvalid() && CurrentIR.GetNode(Value) == Expected;
}

bool IsZeroNode(IR::IRListView &CurrentIR, IR::OrderedNodeWrapper Value) {
  return !Value.IsInvalid() &&
         IsConstantNode(CurrentIR, CurrentIR.GetNode(Value), 0);
}

bool GetBlockExit(IR::IRListView &CurrentIR, IR::Ref BlockNode,
                  IR::Ref &ExitNode, IR::IROp_Header *&ExitHeader) {
  const auto *Block = CurrentIR.GetOp<IR::IROp_CodeBlock>(BlockNode);
  auto CodeLast = CurrentIR.at(Block->Last);
  --CodeLast;
  auto [Node, Header] = CodeLast();
  ExitNode = Node;
  ExitHeader = Header;
  return Header->Op == IR::OP_CONDJUMP || Header->Op == IR::OP_JUMP;
}

// This is deliberately limited to the full-SMC guard shape currently emitted
// by the Wasm frontend. It preserves the producer and its materialized flags:
// the failure edge can deopt, while the unique successful edge can compare the
// arithmetic SSA result or the original operands of a SubNZCV producer.
bool FoldSMCGuardedFlagResultBranch(IR::IREmitter *IREmit,
                                    IR::IRListView &CurrentIR,
                                    IR::IROp_CondJump *Op, IR::Ref CodeNode) {
  if (!Op->FromNZCV || !IsIntegerCompareCondition(Op->Cond)) {
    return false;
  }

  IR::Ref TargetBlockNode = nullptr;
  IR::Ref FirstBlockNode = nullptr;
  uint32_t TargetNodeCount = 0;
  bool TargetBlockShapeValid = true;

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    if (FirstBlockNode == nullptr) {
      FirstBlockNode = BlockNode;
    }

    uint32_t CodeIndex = 0;
    bool ContainsTarget = false;
    bool BlockShapeValid = true;
    for (auto [Node, Header] : CurrentIR.GetCode(BlockNode)) {
      ++CodeIndex;
      if ((CodeIndex == 1 && Header->Op != IR::OP_BEGINBLOCK) ||
          (CodeIndex == 2 &&
           (Node != CodeNode || Header->Op != IR::OP_CONDJUMP)) ||
          (CodeIndex == 3 && Header->Op != IR::OP_ENDBLOCK) || CodeIndex > 3) {
        BlockShapeValid = false;
      }
      if (Node == CodeNode) {
        ContainsTarget = true;
        ++TargetNodeCount;
        if (CodeIndex != 2 || Header->Op != IR::OP_CONDJUMP) {
          BlockShapeValid = false;
        }
      }
    }
    if (ContainsTarget) {
      TargetBlockNode = BlockNode;
      TargetBlockShapeValid = BlockShapeValid && CodeIndex == 3;
    }
  }

  if (TargetBlockNode == nullptr || TargetBlockNode == FirstBlockNode ||
      TargetNodeCount != 1 || !TargetBlockShapeValid ||
      CurrentIR.GetOp<IR::IROp_CodeBlock>(TargetBlockNode)->EntryPoint) {
    return false;
  }

  IR::Ref SourceBlockNode = nullptr;
  uint32_t IncomingEdges = 0;
  bool IncomingIsFalseEdge = false;

  // Count each explicit edge separately. In particular, a CondJump with both
  // targets equal contributes two predecessors and is rejected. The implicit
  // entry edges are excluded by rejecting entry blocks above.
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    IR::Ref ExitNode = nullptr;
    IR::IROp_Header *ExitHeader = nullptr;
    if (!GetBlockExit(CurrentIR, BlockNode, ExitNode, ExitHeader)) {
      continue;
    }

    if (ExitHeader->Op == IR::OP_CONDJUMP) {
      const auto *Exit = CurrentIR.GetOp<IR::IROp_CondJump>(ExitNode);
      if (IsNode(CurrentIR, Exit->TrueBlock, TargetBlockNode)) {
        ++IncomingEdges;
        SourceBlockNode = BlockNode;
        IncomingIsFalseEdge = false;
      }
      if (IsNode(CurrentIR, Exit->FalseBlock, TargetBlockNode)) {
        ++IncomingEdges;
        SourceBlockNode = BlockNode;
        IncomingIsFalseEdge = true;
      }
    } else if (IsNode(CurrentIR, ExitHeader->Args[0], TargetBlockNode)) {
      ++IncomingEdges;
      SourceBlockNode = BlockNode;
      IncomingIsFalseEdge = false;
    }
  }

  if (IncomingEdges != 1 || SourceBlockNode == nullptr ||
      !IncomingIsFalseEdge) {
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
  bool FoundNarrowFlagSub = false;

  for (auto [Node, Header] : CurrentIR.GetCode(SourceBlockNode)) {
    if (Node == GuardNode) {
      break;
    }

    if (ProducerNode == nullptr) {
      if (Header->Op == IR::OP_ADDWITHFLAGS ||
          Header->Op == IR::OP_SUBWITHFLAGS || Header->Op == IR::OP_SUBNZCV) {
        ++ProducerCount;
        ProducerNode = Node;
        const bool IsCompare = Header->Op == IR::OP_SUBNZCV;
        const bool IsWide = Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit;
        if (IsCompare ? (Node->GetUses() != 0 || (!IsWide && !IsNarrowCompareSize(Header->Size)))
                      : (Node->GetUses() == 0 || !IsWide || !IsZeroTestBranchCondition(Op->Cond))) {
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
    case IR::OP_SUB: {
      // The frontend computes an additional i32 difference for PF when
      // materializing a narrow CMP. Admit only that exact subtraction.
      const auto* Producer = CurrentIR.GetOp<IR::IROp_Header>(ProducerNode);
      if (ValidateCount != 0 || FoundNarrowFlagSub || Header->Size != IR::OpSize::i32Bit ||
          Producer->Op != IR::OP_SUBNZCV || !IsNarrowCompareSize(Producer->Size)) {
        return false;
      }
      const auto* Compare = CurrentIR.GetOp<IR::IROp_SubNZCV>(ProducerNode);
      const auto* Sub = CurrentIR.GetOp<IR::IROp_Sub>(Node);
      if (!IsSSAOperand(Compare->Src1) || !IsSSAOperand(Compare->Src2) ||
          !IsSSAOperand(Sub->Src1) || !IsSSAOperand(Sub->Src2) ||
          CurrentIR.GetNode(Sub->Src1) != CurrentIR.GetNode(Compare->Src1) ||
          CurrentIR.GetNode(Sub->Src2) != CurrentIR.GetNode(Compare->Src2)) {
        return false;
      }
      FoundNarrowFlagSub = true;
      break;
    }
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
  bool PreservesCondition = HasNoNZCVMaterialization;
  if (HasCompleteNZCVMaterialization) {
    const auto *LoadNZCVHeader = CurrentIR.GetOp<IR::IROp_Header>(LoadNZCVNode);
    const auto *XorHeader = CurrentIR.GetOp<IR::IROp_Header>(XorNode);
    const auto *StoreNZCVHeader =
        CurrentIR.GetOp<IR::IROp_Header>(StoreNZCVNode);
    const auto *Xor = CurrentIR.GetOp<IR::IROp_Xor>(XorNode);
    const auto *StoreNZCV = CurrentIR.GetOp<IR::IROp_StoreNZCV>(StoreNZCVNode);
    const IR::Ref XorSrc1 = CurrentIR.GetNode(Xor->Src1);
    const IR::Ref XorSrc2 = CurrentIR.GetNode(Xor->Src2);
    // This materialization flips only carry. Equality and signed order do
    // not consume carry, but unsigned comparisons must keep their flag test.
    PreservesCondition = (IsZeroTestBranchCondition(Op->Cond) || IsSignedIntegerCompareCondition(Op->Cond)) &&
                        LoadNZCVHeader->Op == IR::OP_LOADNZCV &&
                        LoadNZCVHeader->Size == IR::OpSize::i32Bit &&
                        XorHeader->Size == IR::OpSize::i32Bit &&
                        StoreNZCVHeader->Size == IR::OpSize::i32Bit &&
                        ((XorSrc1 == LoadNZCVNode &&
                          IsConstantNode(CurrentIR, XorSrc2, 0x20000000)) ||
                         (XorSrc2 == LoadNZCVNode &&
                          IsConstantNode(CurrentIR, XorSrc1, 0x20000000))) &&
                        IsNode(CurrentIR, StoreNZCV->Value, XorNode);
  }
  if (!PreservesCondition || !OrIsValidateResult || Validate->CodeLength == 0 ||
      Guard->CompareSize != GuardOrHeader->Size ||
      !IsNode(CurrentIR, Guard->Cmp1, GuardOrNode)) {
    return false;
  }

  const auto *ProducerHeader = CurrentIR.GetOp<IR::IROp_Header>(ProducerNode);
  IR::Ref CompareLeft = ProducerNode;
  IR::Ref CompareRight = nullptr;
  IR::OpSize CompareSize = ProducerHeader->Size;
  if (ProducerHeader->Op == IR::OP_SUBNZCV) {
    // Retain the subtraction flags for deopt and later flag consumers.
    const auto *Compare = CurrentIR.GetOp<IR::IROp_SubNZCV>(ProducerNode);
    if (!IsSSAOperand(Compare->Src1) || !IsSSAOperand(Compare->Src2)) {
      return false;
    }
    CompareLeft = CurrentIR.GetNode(Compare->Src1);
    CompareRight = CurrentIR.GetNode(Compare->Src2);
    if (IsNarrowCompareSize(CompareSize)) {
      const auto SavedWriteCursor = IREmit->GetWriteCursor();
      IREmit->SetWriteCursorBefore(CodeNode);
      WidenNarrowCompareOperands(IREmit, CurrentIR, Op->Cond, CompareSize, CompareLeft, CompareRight);
      IREmit->SetWriteCursor(SavedWriteCursor);
    }
  } else {
    const auto SavedWriteCursor = IREmit->GetWriteCursor();
    IREmit->SetWriteCursorBefore(CodeNode);
    CompareRight = IREmit->_InlineConstant(0);
    IREmit->SetWriteCursor(SavedWriteCursor);
  }

  IREmit->ReplaceNodeArgument(CodeNode, 0, CompareLeft);
  IREmit->ReplaceNodeArgument(CodeNode, 1, CompareRight);
  Op->FromNZCV = false;
  Op->CompareSize = CompareSize;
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

  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    IR::Ref ExitNode = nullptr;
    IR::IROp_Header *ExitHeader = nullptr;
    if (!GetBlockExit(CurrentIR, BlockNode, ExitNode, ExitHeader) ||
        ExitHeader->Op != IR::OP_CONDJUMP) {
      continue;
    }

    auto *Branch = CurrentIR.GetOp<IR::IROp_CondJump>(ExitNode);
    if (!Branch->FromNZCV || !IsIntegerCompareCondition(Branch->Cond)) {
      continue;
    }

    FoldSMCGuardedFlagResultBranch(IREmit, CurrentIR, Branch, ExitNode);
  }
}

bool FoldDeadCompareBranch(IR::IREmitter *IREmit, IR::IRListView &CurrentIR,
                           IR::IROp_CondJump *Op, IR::Ref CodeNode) {
  if (IREmit == nullptr || Op == nullptr || CodeNode == nullptr ||
      CurrentIR.GetOp<IR::IROp_Header>(CodeNode)->Op != IR::OP_CONDJUMP ||
      CurrentIR.GetOp<IR::IROp_CondJump>(CodeNode) != Op || !Op->FromNZCV ||
      !IsIntegerCompareCondition(Op->Cond)) {
    return false;
  }

  auto PrevWrap = CodeNode->Header.Previous;
  if (PrevWrap.IsInvalid()) {
    return false;
  }

  if (CurrentIR.GetOp<IR::IROp_Header>(PrevWrap)->Op == IR::OP_BEGINBLOCK &&
      FoldSMCGuardedFlagResultBranch(IREmit, CurrentIR, Op, CodeNode)) {
    return true;
  }

  auto Prev = CurrentIR.GetOp<IR::IROp_Header>(PrevWrap);
  while (IsFlagNeutralGap(Prev->Op)) {
    PrevWrap = CurrentIR.GetNode(PrevWrap)->Header.Previous;
    if (PrevWrap.IsInvalid()) {
      return false;
    }
    Prev = CurrentIR.GetOp<IR::IROp_Header>(PrevWrap);
  }

  if (Prev->Op == IR::OP_TESTNZ || Prev->Op == IR::OP_TESTZ) {
    return FoldTestBranch(IREmit, CurrentIR, Op, CodeNode,
                          CurrentIR.GetNode(PrevWrap));
  }

  if (Prev->Op == IR::OP_ADDNZCV) {
    return FoldAddZeroBranch(IREmit, CurrentIR, Op, CodeNode, CurrentIR.GetNode(PrevWrap));
  }

  if (Prev->Op == IR::OP_ADDWITHFLAGS) {
    return FoldAddWithFlagsZeroBranch(IREmit, CurrentIR, Op, CodeNode, CurrentIR.GetNode(PrevWrap));
  }

  if (Prev->Op == IR::OP_SUBWITHFLAGS) {
    return FoldSubWithFlagsZeroBranch(IREmit, CurrentIR, Op, CodeNode, CurrentIR.GetNode(PrevWrap));
  }

  if (Prev->Op != IR::OP_SUBNZCV ||
      (!IsNarrowCompareSize(Prev->Size) && Prev->Size != IR::OpSize::i32Bit && Prev->Size != IR::OpSize::i64Bit)) {
    return false;
  }

  auto CompareNode = CurrentIR.GetNode(PrevWrap);
  // SubNZCV has no SSA result. Refuse to unlink a malformed or extended IR op
  // if it has acquired a value use; its flag side effect is dead by contract.
  if (CompareNode->GetUses() != 0) {
    return false;
  }

  const auto* Compare = CurrentIR.GetOp<IR::IROp_SubNZCV>(CompareNode);
  if (!IsSSAOperand(Compare->Src1) || !IsSSAOperand(Compare->Src2)) {
    return false;
  }
  IR::Ref CompareLeft = CurrentIR.GetNode(Compare->Src1);
  IR::Ref CompareRight = CurrentIR.GetNode(Compare->Src2);
  IR::OpSize CompareSize = Compare->Header.Size;
  if (IsNarrowCompareSize(CompareSize)) {
    const auto SavedWriteCursor = IREmit->GetWriteCursor();
    IREmit->SetWriteCursorBefore(CompareNode);
    WidenNarrowCompareOperands(IREmit, CurrentIR, Op->Cond, CompareSize, CompareLeft, CompareRight);
    IREmit->SetWriteCursor(SavedWriteCursor == CompareNode ? CompareRight : SavedWriteCursor);
  }

  IREmit->ReplaceNodeArgument(CodeNode, 0, CompareLeft);
  IREmit->ReplaceNodeArgument(CodeNode, 1, CompareRight);
  Op->FromNZCV = false;
  Op->CompareSize = CompareSize;
  IREmit->Remove(CompareNode);
  return true;
}
} // namespace FEXCore::CPU::Wasm64
