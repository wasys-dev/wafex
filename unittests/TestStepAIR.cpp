// SPDX-License-Identifier: MIT
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/CodeManager.h"

#include <CodeEmitter/Wasm/Emitter.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace FEXCore::Assert {
[[noreturn]] void ForcedAssert() {
  std::abort();
}
} // namespace FEXCore::Assert

namespace FEXCore::CPU::CPUBackend {
const uint8_t* GetIndexedVectorConstantData(FEXCore::IR::IndexNamedVectorConstant) {
  return nullptr;
}
} // namespace FEXCore::CPU::CPUBackend

namespace FEXCore::IR {
bool GetHasDest(IROps) {
  return false;
}
uint8_t GetRAArgs(IROps) {
  return 0;
}
std::string_view const& GetName(IROps Op) {
  static const std::string_view kCodeBlock = "CodeBlock";
  static const std::string_view kBeginBlock = "BeginBlock";
  static const std::string_view kEndBlock = "EndBlock";
  static const std::string_view kInlineConst = "InlineConstant";
  static const std::string_view kCondJump = "CondJump";
  static const std::string_view kExitFunction = "ExitFunction";
  static const std::string_view kUnknown = "Unknown";
  switch (Op) {
  case IROps::OP_CODEBLOCK: return kCodeBlock;
  case IROps::OP_BEGINBLOCK: return kBeginBlock;
  case IROps::OP_ENDBLOCK: return kEndBlock;
  case IROps::OP_INLINECONSTANT: return kInlineConst;
  case IROps::OP_CONDJUMP: return kCondJump;
  case IROps::OP_EXITFUNCTION: return kExitFunction;
  default: return kUnknown;
  }
}
} // namespace FEXCore::IR

namespace {

struct SyntheticIR {
  std::vector<uint8_t> Data;
  std::vector<uint8_t> List;

  static size_t Align8(size_t V) { return (V + 7) & ~size_t{7}; }

  template<typename T>
  FEXCore::IR::OrderedNodeWrapper AppendOp(FEXCore::IR::IROps Op, FEXCore::IR::OpSize Size, uint8_t NumArgs, T** OutOp) {
    const size_t OpSizeBytes = Align8(sizeof(T));
    const size_t Offset = Data.size();
    Data.resize(Offset + OpSizeBytes, 0);
    auto* Hdr = reinterpret_cast<FEXCore::IR::IROp_Header*>(Data.data() + Offset);
    Hdr->Op = Op;
    Hdr->Size = Size;
    Hdr->ElementSize = Size;
    (void)NumArgs;

    const size_t NodeOffset = List.size();
    List.resize(NodeOffset + sizeof(FEXCore::IR::OrderedNode), 0);
    auto* Node = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + NodeOffset);
    Node->Header.Value.SetOffset(0, Offset);
    *OutOp = reinterpret_cast<T*>(Data.data() + Offset);
    FEXCore::IR::OrderedNodeWrapper Wrap;
    Wrap.SetOffset(0, NodeOffset);
    return Wrap;
  }

  void LinkBlock(FEXCore::IR::OrderedNodeWrapper BlockWrap, FEXCore::IR::OrderedNodeWrapper LastWrap) {
    auto* BlockNode = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + BlockWrap.NodeOffset);
    auto* BlockOp = reinterpret_cast<FEXCore::IR::IROp_CodeBlock*>(Data.data() + BlockNode->Header.Value.NodeOffset);
    BlockOp->Last = LastWrap;
  }

  void LinkNext(FEXCore::IR::OrderedNodeWrapper PrevWrap, FEXCore::IR::OrderedNodeWrapper NextWrap) {
    auto* Prev = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + PrevWrap.NodeOffset);
    Prev->Header.Next = NextWrap;
  }

  FEXCore::IR::IROp_IRHeader* Hdr = nullptr;
  FEXCore::IR::OrderedNodeWrapper HdrWrap;

  FEXCore::IR::IRListView View(uint32_t BlockCount, FEXCore::IR::OrderedNodeWrapper FirstBlock) {
    auto* HdrNode = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + HdrWrap.NodeOffset);
    Hdr = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(Data.data() + HdrNode->Header.Value.NodeOffset);
    Hdr->BlockCount = BlockCount;
    Hdr->PostRA = true;
    Hdr->Blocks = FirstBlock;
    return FEXCore::IR::IRListView(Data.data(), List.data(), Data.size(), List.size());
  }

  void InitHeader() {
    Data.clear();
    Data.reserve(65536);
    List.clear();
    List.reserve(65536);
    List.resize(sizeof(FEXCore::IR::OrderedNode), 0); // node 0 sentinel
    HdrWrap = AppendOp(FEXCore::IR::IROps::OP_IRHEADER, FEXCore::IR::OpSize::iInvalid, 0, &Hdr);
  }
};

std::vector<uint8_t> EncodeULEB128(uint32_t Value) {
  std::vector<uint8_t> Out;
  do {
    uint8_t Byte = static_cast<uint8_t>(Value & 0x7Fu);
    Value >>= 7;
    if (Value != 0) Byte |= 0x80u;
    Out.push_back(Byte);
  } while (Value != 0);
  return Out;
}

size_t CountPattern(const fextl::vector<uint8_t>& Haystack, const std::vector<uint8_t>& Needle) {
  size_t Count = 0;
  for (size_t I = 0; I + Needle.size() <= Haystack.size(); ++I) {
    if (std::memcmp(Haystack.data() + I, Needle.data(), Needle.size()) == 0) {
      ++Count;
    }
  }
  return Count;
}

size_t FindPattern(const fextl::vector<uint8_t>& Haystack, const std::vector<uint8_t>& Needle, size_t Start = 0) {
  for (size_t I = Start; I + Needle.size() <= Haystack.size(); ++I) {
    if (std::memcmp(Haystack.data() + I, Needle.data(), Needle.size()) == 0) {
      return I;
    }
  }
  return static_cast<size_t>(-1);
}

std::vector<uint8_t> BuildValidatableModule(const fextl::vector<uint8_t>& BodyBytes) {
  CodeEmitter::ModuleConfig Cfg{CodeEmitter::TableIndexWidth::I64};
  CodeEmitter::ModuleBuilder Builder{Cfg};
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());
  assert(BlockTypeIdx == 0);
  assert(Builder.ImportSharedMemory64("env", "memory", 0, 262144));
  assert(Builder.TryImportTable("env", "__indirect_function_table", 0));

  CodeEmitter::FunctionType ResolveType{
    {CodeEmitter::ValType::I64},
    {CodeEmitter::ValType::I64},
  };
  const uint32_t ResolveTypeIdx = Builder.GetOrAddType(ResolveType);
  const auto ResolveImp = Builder.TryImportFunction("env", "FEXWasmResolveTailTarget", ResolveTypeIdx);
  assert(ResolveImp && *ResolveImp == 0);

  const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
  assert(Builder.SetCodeBody(FuncIdx, {BodyBytes.data(), BodyBytes.size()}));
  assert(Builder.ExportFunction(FuncIdx, "b0"));
  auto Vec = Builder.Finalize();
  return std::vector<uint8_t>(Vec.begin(), Vec.end());
}

void TestSingleExitBudgetSingleLoadAndShortCircuit() {
  SyntheticIR Builder;
  Builder.InitHeader();

  FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
  auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
  B0->EntryPoint = true;
  B0->GuestBlockBoundary = true;
  B0->GuestEntryOffset = 0;

  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
  B0->Begin = Begin0W;

  FEXCore::IR::IROp_InlineConstant* C0 = nullptr;
  auto C0W = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &C0);
  C0->Constant = 0x12345678ULL;

  FEXCore::IR::IROp_ExitFunction* Exit0 = nullptr;
  auto Exit0W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit0);
  Exit0->NewRIP = C0W;
  Exit0->Hint = FEXCore::IR::BranchHint::None;

  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  Builder.LinkNext(Begin0W, C0W);
  Builder.LinkNext(C0W, Exit0W);
  Builder.LinkNext(Exit0W, End0W);
  Builder.LinkBlock(B0W, End0W);

  FEXCore::CPU::WasmSystemImports Imports;
  Imports.ResolveTailTarget = 0;
  Imports.TailBlockType = 0;

  const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports);

  // i64.load32_u align=2 offset=CooperativeDispatchBudget
  const uint32_t BudgetOffset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget));
  std::vector<uint8_t> LoadBudget = {0x35, 0x02};
  auto EncOff = EncodeULEB128(BudgetOffset);
  LoadBudget.insert(LoadBudget.end(), EncOff.begin(), EncOff.end());

  // 1 load in EmitDispatchBudgetCheck + 1 load in EmitTailExitSequence = 2 total.
  assert(CountPattern(Res.FunctionBody, LoadBudget) == 2);

  // First load must be followed immediately by local.tee <WasmScratchLocal0> (0x22, non-zero local).
  const size_t FirstLoad = FindPattern(Res.FunctionBody, LoadBudget);
  assert(FirstLoad != static_cast<size_t>(-1));
  assert(FirstLoad + LoadBudget.size() + 2 <= Res.FunctionBody.size());
  assert(Res.FunctionBody[FirstLoad + LoadBudget.size()] == 0x22);
  assert(Res.FunctionBody[FirstLoad + LoadBudget.size() + 1] != 0x00);

  // Second load (Budget==0 short-circuit) must precede call 0 (0x10, 0x00).
  const size_t SecondLoad = FindPattern(Res.FunctionBody, LoadBudget, FirstLoad + 1);
  const size_t CallResolve = FindPattern(Res.FunctionBody, {0x10, 0x00});
  assert(SecondLoad != static_cast<size_t>(-1));
  assert(CallResolve != static_cast<size_t>(-1));
  assert(SecondLoad < CallResolve);
  assert(CountPattern(Res.FunctionBody, {0x10, 0x00}) == 1);
}

void TestMultiExitSharedTailExit(const char* OutWasmPath) {
  SyntheticIR Builder;
  Builder.InitHeader();

  FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
  auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
  B0->EntryPoint = true;
  B0->GuestBlockBoundary = true;
  B0->GuestEntryOffset = 0;

  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
  B0->Begin = Begin0W;

  FEXCore::IR::IROp_InlineConstant* CondVal = nullptr;
  auto CondValW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &CondVal);
  CondVal->Constant = 1;

  FEXCore::IR::IROp_InlineConstant* ZeroVal = nullptr;
  auto ZeroValW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &ZeroVal);
  ZeroVal->Constant = 0;

  // Create B1 and B2 first so B0's CondJump can point to them.
  FEXCore::IR::IROp_CodeBlock* B1 = nullptr;
  auto B1W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B1);
  B1->GuestEntryOffset = 4;

  FEXCore::IR::IROp_CodeBlock* B2 = nullptr;
  auto B2W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B2);
  B2->GuestEntryOffset = 8;

  FEXCore::IR::IROp_CondJump* CJ = nullptr;
  auto CJW = Builder.AppendOp(FEXCore::IR::IROps::OP_CONDJUMP, FEXCore::IR::OpSize::i64Bit, 4, &CJ);
  CJ->Cmp1 = CondValW;
  CJ->Cmp2 = ZeroValW;
  CJ->CompareSize = FEXCore::IR::OpSize::i64Bit;
  CJ->Cond = FEXCore::IR::CondClass::NEQ;
  CJ->TrueBlock = B1W;
  CJ->FalseBlock = B2W;
  CJ->FromNZCV = false;

  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  // B1: exit to 0x111100
  FEXCore::IR::IROp_BeginBlock* Begin1 = nullptr;
  auto Begin1W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin1);
  B1->Begin = Begin1W;
  FEXCore::IR::IROp_InlineConstant* RIP1 = nullptr;
  auto RIP1W = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &RIP1);
  RIP1->Constant = 0x111100ULL;
  FEXCore::IR::IROp_ExitFunction* Exit1 = nullptr;
  auto Exit1W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit1);
  Exit1->NewRIP = RIP1W;
  Exit1->Hint = FEXCore::IR::BranchHint::None;
  FEXCore::IR::IROp_EndBlock* End1 = nullptr;
  auto End1W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End1);
  End1->BlockHeader = B1W;

  // B2: exit to 0x222200
  FEXCore::IR::IROp_BeginBlock* Begin2 = nullptr;
  auto Begin2W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin2);
  B2->Begin = Begin2W;
  FEXCore::IR::IROp_InlineConstant* RIP2 = nullptr;
  auto RIP2W = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &RIP2);
  RIP2->Constant = 0x222200ULL;
  FEXCore::IR::IROp_ExitFunction* Exit2 = nullptr;
  auto Exit2W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit2);
  Exit2->NewRIP = RIP2W;
  Exit2->Hint = FEXCore::IR::BranchHint::None;
  FEXCore::IR::IROp_EndBlock* End2 = nullptr;
  auto End2W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End2);
  End2->BlockHeader = B2W;

  Builder.LinkNext(B0W, B1W);
  Builder.LinkNext(B1W, B2W);
  Builder.LinkNext(Begin0W, CondValW);
  Builder.LinkNext(CondValW, ZeroValW);
  Builder.LinkNext(ZeroValW, CJW);
  Builder.LinkNext(CJW, End0W);
  Builder.LinkNext(Begin1W, RIP1W);
  Builder.LinkNext(RIP1W, Exit1W);
  Builder.LinkNext(Exit1W, End1W);
  Builder.LinkNext(Begin2W, RIP2W);
  Builder.LinkNext(RIP2W, Exit2W);
  Builder.LinkNext(Exit2W, End2W);
  Builder.LinkBlock(B0W, End0W);
  Builder.LinkBlock(B1W, End1W);
  Builder.LinkBlock(B2W, End2W);

  FEXCore::CPU::WasmSystemImports Imports;
  Imports.ResolveTailTarget = 0;
  Imports.TailBlockType = 0;

  const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(3, B0W), 0x100000ULL, false, std::nullopt, Imports);

  // Both ExitFunctions share one SharedTailExit: ResolveTailTarget is called ONCE!
  assert(CountPattern(Res.FunctionBody, {0x10, 0x00}) == 1);

  // Only 2 budget loads total (1 at entry B0, 1 in SharedTailExit).
  const uint32_t BudgetOffset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget));
  std::vector<uint8_t> LoadBudget = {0x35, 0x02};
  auto EncOff = EncodeULEB128(BudgetOffset);
  LoadBudget.insert(LoadBudget.end(), EncOff.begin(), EncOff.end());
  assert(CountPattern(Res.FunctionBody, LoadBudget) == 2);

  if (OutWasmPath != nullptr) {
    const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
    std::ofstream Out{OutWasmPath, std::ios::binary};
    assert(Out.good());
    Out.write(reinterpret_cast<const char*>(ModuleBytes.data()), static_cast<std::streamsize>(ModuleBytes.size()));
    assert(Out.good());
  }
}

} // namespace

int main(int Argc, char** Argv) {
  LogMan::Throw::InstallHandler([](const char* Msg) {
    std::fprintf(stderr, "THROW: %s\n", Msg);
    std::abort();
  });
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char* Msg) {
    std::fprintf(stderr, "MSG: %s\n", Msg);
  });
  TestSingleExitBudgetSingleLoadAndShortCircuit();
  TestMultiExitSharedTailExit(Argc >= 2 ? Argv[1] : nullptr);
  std::puts("TestStepAIR: all pass");
  return 0;
}
