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
  const auto ResolveImp = Builder.TryImportFunction("env", "WafexResolveTailTarget", ResolveTypeIdx);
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

  // 1 load in EmitDispatchBudgetCheck (no reload in EmitTailExitSequence).
  assert(CountPattern(Res.FunctionBody, LoadBudget) == 1);

  // First load must be followed immediately by local.tee <WasmScratchLocal0> (0x22, non-zero local).
  const size_t FirstLoad = FindPattern(Res.FunctionBody, LoadBudget);
  assert(FirstLoad != static_cast<size_t>(-1));
  assert(FirstLoad + LoadBudget.size() + 2 <= Res.FunctionBody.size());
  assert(Res.FunctionBody[FirstLoad + LoadBudget.size()] == 0x22);
  assert(Res.FunctionBody[FirstLoad + LoadBudget.size() + 1] != 0x00);

  const size_t CallResolve = FindPattern(Res.FunctionBody, {0x10, 0x00});
  assert(CallResolve != static_cast<size_t>(-1));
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

  // Only 1 budget load total (at entry B0; SharedTailExit does not reload budget).
  const uint32_t BudgetOffset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget));
  std::vector<uint8_t> LoadBudget = {0x35, 0x02};
  auto EncOff = EncodeULEB128(BudgetOffset);
  LoadBudget.insert(LoadBudget.end(), EncOff.begin(), EncOff.end());
  assert(CountPattern(Res.FunctionBody, LoadBudget) == 1);

  if (OutWasmPath != nullptr) {
    const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
    std::ofstream Out{OutWasmPath, std::ios::binary};
    assert(Out.good());
    Out.write(reinterpret_cast<const char*>(ModuleBytes.data()), static_cast<std::streamsize>(ModuleBytes.size()));
    assert(Out.good());
  }
}

void TestCompat32AddressSizeBlock() {
  SyntheticIR Builder;
  Builder.InitHeader();

  auto SetReg = [&](FEXCore::IR::OrderedNodeWrapper Wrap, FEXCore::IR::RegClass Class, uint8_t Reg) {
    auto* Node = reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + Wrap.NodeOffset);
    Node->Reg = FEXCore::IR::PhysicalRegister(Class, Reg).Raw;
  };

  FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
  auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
  B0->EntryPoint = true;
  B0->GuestBlockBoundary = true;
  B0->GuestEntryOffset = 0;

  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
  B0->Begin = Begin0W;

  FEXCore::IR::IROp_InlineConstant* Sel = nullptr;
  auto SelW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i32Bit, 0, &Sel);
  Sel->Constant = 0x23ULL;

  FEXCore::IR::IROp_WasmLoadSegmentDescriptor* Seg = nullptr;
  auto SegW = Builder.AppendOp(FEXCore::IR::IROps::OP_WASMLOADSEGMENTDESCRIPTOR, FEXCore::IR::OpSize::i64Bit, 1, &Seg);
  Seg->Selector = SelW;
  Seg->SegmentReg = 0x100; // FLAG_FS_PREFIX
  SetReg(SegW, FEXCore::IR::RegClass::GPR, 0);

  FEXCore::IR::IROp_InlineConstant* Base = nullptr;
  auto BaseW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i32Bit, 0, &Base);
  Base->Constant = 0x1000ULL;

  FEXCore::IR::IROp_LoadMem* Load = nullptr;
  auto LoadW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADMEM, FEXCore::IR::OpSize::i32Bit, 2, &Load);
  Load->Class = FEXCore::IR::RegClass::GPR;
  Load->Addr = BaseW;
  Load->Offset = SegW;
  Load->OffsetType = FEXCore::IR::MemOffsetType::UXTW;
  Load->OffsetScale = 1;
  Load->Align = FEXCore::IR::OpSize::i32Bit;
  SetReg(LoadW, FEXCore::IR::RegClass::GPR, 1);

  FEXCore::IR::IROp_StoreMem* Store = nullptr;
  auto StoreW = Builder.AppendOp(FEXCore::IR::IROps::OP_STOREMEM, FEXCore::IR::OpSize::i32Bit, 3, &Store);
  Store->Class = FEXCore::IR::RegClass::GPR;
  Store->Value = LoadW;
  Store->Addr = BaseW;
  Store->Offset = SegW;
  Store->OffsetType = FEXCore::IR::MemOffsetType::UXTW;
  Store->OffsetScale = 1;
  Store->Align = FEXCore::IR::OpSize::i32Bit;

  FEXCore::IR::IROp_InlineEntrypointOffset* NextRIP = nullptr;
  auto NextRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i32Bit, 0, &NextRIP);
  NextRIP->Offset = 0x10;

  FEXCore::IR::IROp_ExitFunction* Exit0 = nullptr;
  auto Exit0W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit0);
  Exit0->NewRIP = NextRIPW;
  Exit0->Hint = FEXCore::IR::BranchHint::None;

  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  Builder.LinkNext(Begin0W, SelW);
  Builder.LinkNext(SelW, SegW);
  Builder.LinkNext(SegW, BaseW);
  Builder.LinkNext(BaseW, LoadW);
  Builder.LinkNext(LoadW, StoreW);
  Builder.LinkNext(StoreW, NextRIPW);
  Builder.LinkNext(NextRIPW, Exit0W);
  Builder.LinkNext(Exit0W, End0W);
  Builder.LinkBlock(B0W, End0W);

  FEXCore::CPU::WasmSystemImports Imports;
  Imports.SegmentDescriptor = 10;
  Imports.MemoryLoad = 20;
  Imports.MemoryStore = 30;

  const auto Res = FEXCore::CPU::CompileWasm64IR(
    Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports, FEXCore::IR::OpSize::i32Bit);

  assert(!Res.FunctionBody.empty());
  assert(Res.GuestEntry == 0x100000ULL);
  assert(Res.UsedImports.size() == 3);
  assert(Res.UsedImports[0] == 10); // WafexLoadSegmentDescriptor
  assert(Res.UsedImports[1] == 20); // WafexMemoryLoad
  assert(Res.UsedImports[2] == 30); // WafexMemoryStore
  assert(CountPattern(Res.FunctionBody, {0x10, 0x00}) == 1);
  assert(CountPattern(Res.FunctionBody, {0x10, 0x01}) == 1);
  assert(CountPattern(Res.FunctionBody, {0x10, 0x02}) == 1);
  assert(CountPattern(Res.FunctionBody, {0xa7, 0xad}) >= 2); // UXTW i32.wrap_i64 + i64.extend_i32_u
}

void TestRepMovsMaterializesDirectionFlag() {
  SyntheticIR Builder;
  Builder.InitHeader();

  auto SetReg = [&](FEXCore::IR::OrderedNodeWrapper Wrap, FEXCore::IR::RegClass Class, uint8_t Reg) {
    auto* Node = Builder.GetNode(Wrap);
    Node->Reg = FEXCore::IR::PhysicalRegister(Class, Reg).Raw;
  };

  FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
  auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &Begin0);
  Begin0->EntryPoint = true;
  Begin0->GuestEntryOffset = 0;

  FEXCore::IR::IROp_LoadRegister* Dst = nullptr;
  auto DstW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADREGISTER, FEXCore::IR::OpSize::i32Bit, 0, &Dst);
  Dst->Reg = FEXCore::X86State::REG_RDI;
  Dst->Class = FEXCore::IR::RegClass::GPR;
  SetReg(DstW, FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RDI);

  FEXCore::IR::IROp_LoadRegister* Src = nullptr;
  auto SrcW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADREGISTER, FEXCore::IR::OpSize::i32Bit, 0, &Src);
  Src->Reg = FEXCore::X86State::REG_RSI;
  Src->Class = FEXCore::IR::RegClass::GPR;
  SetReg(SrcW, FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RSI);

  FEXCore::IR::IROp_LoadRegister* Len = nullptr;
  auto LenW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADREGISTER, FEXCore::IR::OpSize::i32Bit, 0, &Len);
  Len->Reg = FEXCore::X86State::REG_RCX;
  Len->Class = FEXCore::IR::RegClass::GPR;
  SetReg(LenW, FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RCX);

  FEXCore::IR::IROp_InlineConstant* Dir = nullptr;
  auto DirW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &Dir);
  Dir->Constant = static_cast<uint64_t>(-1LL);

  FEXCore::IR::IROp_MemCpy* Copy = nullptr;
  auto CopyW = Builder.AppendOp(FEXCore::IR::IROps::OP_MEMCPY, FEXCore::IR::OpSize::i32Bit, 4, &Copy);
  Copy->IsAtomic = false;
  Copy->Size = FEXCore::IR::OpSize::i32Bit;
  Copy->Dest = DstW;
  Copy->Src = SrcW;
  Copy->Length = LenW;
  Copy->Direction = DirW;
  Copy->OutDstAddress = FEXCore::IR::OrderedNodeWrapper::WrapOffset(
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RDI).Raw);
  Copy->OutSrcAddress = FEXCore::IR::OrderedNodeWrapper::WrapOffset(
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RSI).Raw);

  FEXCore::IR::IROp_InlineEntrypointOffset* NextRIP = nullptr;
  auto NextRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i32Bit, 0, &NextRIP);
  NextRIP->Offset = 0x2;

  FEXCore::IR::IROp_ExitFunction* Exit0 = nullptr;
  auto Exit0W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit0);
  Exit0->NewRIP = NextRIPW;
  Exit0->Hint = FEXCore::IR::BranchHint::None;

  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  Builder.LinkNext(Begin0W, DstW);
  Builder.LinkNext(DstW, SrcW);
  Builder.LinkNext(SrcW, LenW);
  Builder.LinkNext(LenW, DirW);
  Builder.LinkNext(DirW, CopyW);
  Builder.LinkNext(CopyW, NextRIPW);
  Builder.LinkNext(NextRIPW, Exit0W);
  Builder.LinkNext(Exit0W, End0W);
  Builder.LinkBlock(B0W, End0W);

  FEXCore::CPU::WasmSystemImports Imports;
  Imports.MemoryLoad = 20;
  Imports.MemoryStore = 30;

  const auto Res = FEXCore::CPU::CompileWasm64IR(
    Builder.View(1, B0W), 0x2112efb4ULL, false, std::nullopt, Imports, FEXCore::IR::OpSize::i32Bit);

  // i32.store8 align=0 offset=State.flags[RFLAG_DF_RAW_LOC] must appear in
  // the REP MOVS preemption/fault progress emitter so STD survives preemption.
  const uint32_t DFOffset = static_cast<uint32_t>(
    offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]));
  std::vector<uint8_t> StoreDF = {0x3a, 0x00};
  auto EncOff = EncodeULEB128(DFOffset);
  StoreDF.insert(StoreDF.end(), EncOff.begin(), EncOff.end());
  assert(CountPattern(Res.FunctionBody, StoreDF) >= 1);
}

void TestIntraFunctionExitShortCircuit() {
  // Case 1: Single-EntryPoint self-call block (B0 -> OP_EXITFUNCTION(0x100000)).
  {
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

    FEXCore::IR::IROp_InlineConstant* SelfRIP = nullptr;
    auto SelfRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &SelfRIP);
    SelfRIP->Constant = 0x100000ULL;

    FEXCore::IR::IROp_ExitFunction* Exit0 = nullptr;
    auto Exit0W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit0);
    Exit0->NewRIP = SelfRIPW;
    Exit0->Hint = FEXCore::IR::BranchHint::Call;

    FEXCore::IR::IROp_EndBlock* End0 = nullptr;
    auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
    End0->BlockHeader = B0W;

    Builder.LinkNext(Begin0W, SelfRIPW);
    Builder.LinkNext(SelfRIPW, Exit0W);
    Builder.LinkNext(Exit0W, End0W);
    Builder.LinkBlock(B0W, End0W);

    FEXCore::CPU::WasmSystemImports Imports;
    Imports.ResolveTailTarget = 0;
    Imports.TailBlockType = 0;

    const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports);
    assert(CountPattern(Res.FunctionBody, {0x10, 0x00}) == 0);

    const uint32_t BudgetOffset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget));
    std::vector<uint8_t> LoadBudget = {0x35, 0x02};
    auto EncOff = EncodeULEB128(BudgetOffset);
    LoadBudget.insert(LoadBudget.end(), EncOff.begin(), EncOff.end());
    assert(CountPattern(Res.FunctionBody, LoadBudget) == 1);

    const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
    assert(!ModuleBytes.empty());
  }

  // Case 2: 2-EntryPoint recursive pattern (B0 -> constant call 0x100000, B1 -> dynamic Return).
  {
    SyntheticIR Builder;
    Builder.InitHeader();

    FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
    auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
    B0->EntryPoint = true;
    B0->GuestBlockBoundary = true;
    B0->GuestEntryOffset = 0;

    FEXCore::IR::IROp_CodeBlock* B1 = nullptr;
    auto B1W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B1);
    B1->EntryPoint = true;
    B1->GuestBlockBoundary = true;
    B1->GuestEntryOffset = 0x20;

    FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
    auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
    B0->Begin = Begin0W;
    FEXCore::IR::IROp_InlineConstant* SelfRIP = nullptr;
    auto SelfRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &SelfRIP);
    SelfRIP->Constant = 0x100000ULL;
    FEXCore::IR::IROp_ExitFunction* Exit0 = nullptr;
    auto Exit0W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit0);
    Exit0->NewRIP = SelfRIPW;
    Exit0->Hint = FEXCore::IR::BranchHint::Call;
    FEXCore::IR::IROp_EndBlock* End0 = nullptr;
    auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
    End0->BlockHeader = B0W;

    FEXCore::IR::IROp_BeginBlock* Begin1 = nullptr;
    auto Begin1W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin1);
    B1->Begin = Begin1W;
    FEXCore::IR::IROp_LoadContext* RetRIP = nullptr;
    auto RetRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, 0, &RetRIP);
    RetRIP->Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
    RetRIP->Class = FEXCore::IR::RegClass::GPR;
    FEXCore::IR::IROp_ExitFunction* Exit1 = nullptr;
    auto Exit1W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit1);
    Exit1->NewRIP = RetRIPW;
    Exit1->Hint = FEXCore::IR::BranchHint::Return;
    FEXCore::IR::IROp_EndBlock* End1 = nullptr;
    auto End1W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End1);
    End1->BlockHeader = B1W;

    Builder.LinkNext(B0W, B1W);
    Builder.LinkNext(Begin0W, SelfRIPW);
    Builder.LinkNext(SelfRIPW, Exit0W);
    Builder.LinkNext(Exit0W, End0W);
    Builder.LinkNext(Begin1W, RetRIPW);
    Builder.LinkNext(RetRIPW, Exit1W);
    Builder.LinkNext(Exit1W, End1W);
    Builder.LinkBlock(B0W, End0W);
    Builder.LinkBlock(B1W, End1W);

    FEXCore::CPU::WasmSystemImports Imports;
    Imports.ResolveTailTarget = 0;
    Imports.TailBlockType = 0;

    const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(2, B0W), 0x100000ULL, false, std::nullopt, Imports);
    assert(CountPattern(Res.FunctionBody, {0x10, 0x00}) == 1);

    const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
    assert(!ModuleBytes.empty());
  }
}

void TestConstantRaxSyscallSpecialization() {
  // Case 1: Constant RAX = 110 (getppid) emits RawSyscall0 and omits RawSyscall3.
  {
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

    FEXCore::IR::IROp_Constant* RaxConst = nullptr;
    auto RaxConstW = Builder.AppendOp(FEXCore::IR::IROps::OP_CONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &RaxConst);
    RaxConst->Constant = 110;
    reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + RaxConstW.NodeOffset)->Reg =
      FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RAX).Raw;

    FEXCore::IR::IROp_WasmSyscall* Sys = nullptr;
    auto SysW = Builder.AppendOp(FEXCore::IR::IROps::OP_WASMSYSCALL, FEXCore::IR::OpSize::iInvalid, 0, &Sys);
    Sys->IsSyscallInst = true;

    FEXCore::IR::IROp_EndBlock* End0 = nullptr;
    auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
    End0->BlockHeader = B0W;

    Builder.LinkNext(Begin0W, RaxConstW);
    Builder.LinkNext(RaxConstW, SysW);
    Builder.LinkNext(SysW, End0W);
    Builder.LinkBlock(B0W, End0W);

    FEXCore::CPU::WasmSystemImports Imports;
    Imports.ResolveTailTarget = 0;
    Imports.TailBlockType = 0;
    Imports.FastSyscall = 1;
    Imports.RawSyscall0 = 2;
    Imports.RawSyscall3 = 3;

    const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports);
    const auto IsImport = [&](uint32_t GlobalIdx) {
      for (uint32_t LocalIdx = 0; LocalIdx < Res.UsedImports.size(); ++LocalIdx) {
        if (Res.UsedImports[LocalIdx] == GlobalIdx) {
          return CountPattern(Res.FunctionBody, {0x10, static_cast<uint8_t>(LocalIdx)});
        }
      }
      return size_t {0};
    };
    assert(IsImport(2) == 1);
    assert(IsImport(3) == 0);
    assert(!BuildValidatableModule(Res.FunctionBody).empty());
  }

  // Case 2: Constant RAX = 257 (openat, non-fast) skips all inline/fast syscall imports.
  {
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

    FEXCore::IR::IROp_Constant* RaxConst = nullptr;
    auto RaxConstW = Builder.AppendOp(FEXCore::IR::IROps::OP_CONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &RaxConst);
    RaxConst->Constant = 257;
    reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + RaxConstW.NodeOffset)->Reg =
      FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RAX).Raw;

    FEXCore::IR::IROp_WasmSyscall* Sys = nullptr;
    auto SysW = Builder.AppendOp(FEXCore::IR::IROps::OP_WASMSYSCALL, FEXCore::IR::OpSize::iInvalid, 0, &Sys);
    Sys->IsSyscallInst = true;

    FEXCore::IR::IROp_EndBlock* End0 = nullptr;
    auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
    End0->BlockHeader = B0W;

    Builder.LinkNext(Begin0W, RaxConstW);
    Builder.LinkNext(RaxConstW, SysW);
    Builder.LinkNext(SysW, End0W);
    Builder.LinkBlock(B0W, End0W);

    FEXCore::CPU::WasmSystemImports Imports;
    Imports.ResolveTailTarget = 0;
    Imports.TailBlockType = 0;
    Imports.FastSyscall = 1;
    Imports.RawSyscall0 = 2;
    Imports.RawSyscall3 = 3;

    const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports);
    assert(Res.UsedImports.empty());
  }

  // Case 3: Intra-function syscall continuation via OP_INLINEENTRYPOINTOFFSET
  // in both OP_STORECONTEXT(State.rip) and OP_EXITFUNCTION(NewRIP).
  {
    IRBuilder Builder;

    FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
    auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
    B0->GuestEntryOffset = 0;

    FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
    auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
    B0->Begin = Begin0W;

    FEXCore::IR::IROp_InlineEntrypointOffset* SyscallRIP = nullptr;
    auto SyscallRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, 0, &SyscallRIP);
    SyscallRIP->Offset = 0x9;

    FEXCore::IR::IROp_StoreContext* StoreRIP = nullptr;
    auto StoreRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, 1, &StoreRIP);
    StoreRIP->Offset = offsetof(FEXCore::Core::CPUState, rip);
    StoreRIP->Class = FEXCore::IR::RegClass::Invalid;
    StoreRIP->Value = SyscallRIPW;

    FEXCore::IR::IROp_Constant* RaxConst = nullptr;
    auto RaxConstW = Builder.AppendOp(FEXCore::IR::IROps::OP_CONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &RaxConst);
    RaxConst->Constant = 110;
    reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + RaxConstW.NodeOffset)->Reg =
      FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RAX).Raw;

    FEXCore::IR::IROp_WasmSyscall* Sys = nullptr;
    auto SysW = Builder.AppendOp(FEXCore::IR::IROps::OP_WASMSYSCALL, FEXCore::IR::OpSize::iInvalid, 0, &Sys);
    Sys->IsSyscallInst = true;

    FEXCore::IR::IROp_EndBlock* End0 = nullptr;
    auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
    End0->BlockHeader = B0W;

    FEXCore::IR::IROp_CodeBlock* B1 = nullptr;
    auto B1W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B1);
    B1->GuestEntryOffset = 0xb;

    FEXCore::IR::IROp_BeginBlock* Begin1 = nullptr;
    auto Begin1W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin1);
    B1->Begin = Begin1W;

    FEXCore::IR::IROp_InlineEntrypointOffset* NextRIP = nullptr;
    auto NextRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, 0, &NextRIP);
    NextRIP->Offset = 0x200;

    FEXCore::IR::IROp_ExitFunction* Exit1 = nullptr;
    auto Exit1W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit1);
    Exit1->NewRIP = NextRIPW;
    Exit1->Hint = FEXCore::IR::BranchHint::None;

    FEXCore::IR::IROp_EndBlock* End1 = nullptr;
    auto End1W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End1);
    End1->BlockHeader = B1W;

    Builder.LinkNext(B0W, B1W);
    Builder.LinkNext(Begin0W, SyscallRIPW);
    Builder.LinkNext(SyscallRIPW, StoreRIPW);
    Builder.LinkNext(StoreRIPW, RaxConstW);
    Builder.LinkNext(RaxConstW, SysW);
    Builder.LinkNext(SysW, End0W);
    Builder.LinkNext(Begin1W, NextRIPW);
    Builder.LinkNext(NextRIPW, Exit1W);
    Builder.LinkNext(Exit1W, End1W);
    Builder.LinkBlock(B0W, End0W);
    Builder.LinkBlock(B1W, End1W);

    FEXCore::CPU::WasmSystemImports Imports;
    Imports.ResolveTailTarget = 0;
    Imports.TailBlockType = 0;
    Imports.FastSyscall = 1;
    Imports.RawSyscall0 = 2;
    Imports.RawSyscall3 = 3;

    const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(2, B0W), 0x100000ULL, false, std::nullopt, Imports);
    assert(Res.UsedImports.size() == 1 && Res.UsedImports[0] == 2);
  }
}

void TestLocalBudgetInLoop() {
  // 4-block dispatch-table function where B1 is targeted by backward edges.
  SyntheticIR Builder;
  Builder.InitHeader();

  auto MakeBlock = [&](bool Entry, uint64_t Offset) {
    FEXCore::IR::IROp_CodeBlock* B = nullptr;
    auto BW = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B);
    B->EntryPoint = Entry;
    B->GuestBlockBoundary = true;
    B->GuestEntryOffset = Offset;
    return std::pair{BW, B};
  };

  auto [B0W, B0] = MakeBlock(true, 0);
  auto [B1W, B1] = MakeBlock(false, 0x10);
  auto [B2W, B2] = MakeBlock(false, 0x20);
  auto [B3W, B3] = MakeBlock(false, 0x30);

  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
  B0->Begin = Begin0W;
  FEXCore::IR::IROp_Jump* Jmp0 = nullptr;
  auto Jmp0W = Builder.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, 1, &Jmp0);
  Jmp0->TargetBlock = B1W;
  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  FEXCore::IR::IROp_BeginBlock* Begin1 = nullptr;
  auto Begin1W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin1);
  B1->Begin = Begin1W;
  FEXCore::IR::IROp_Jump* Jmp1 = nullptr;
  auto Jmp1W = Builder.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, 1, &Jmp1);
  Jmp1->TargetBlock = B1W;
  FEXCore::IR::IROp_EndBlock* End1 = nullptr;
  auto End1W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End1);
  End1->BlockHeader = B1W;

  FEXCore::IR::IROp_BeginBlock* Begin2 = nullptr;
  auto Begin2W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin2);
  B2->Begin = Begin2W;
  FEXCore::IR::IROp_Jump* Jmp2 = nullptr;
  auto Jmp2W = Builder.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, 1, &Jmp2);
  Jmp2->TargetBlock = B1W;
  FEXCore::IR::IROp_EndBlock* End2 = nullptr;
  auto End2W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End2);
  End2->BlockHeader = B2W;

  FEXCore::IR::IROp_BeginBlock* Begin3 = nullptr;
  auto Begin3W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin3);
  B3->Begin = Begin3W;
  FEXCore::IR::IROp_Jump* Jmp3 = nullptr;
  auto Jmp3W = Builder.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, 1, &Jmp3);
  Jmp3->TargetBlock = B1W;
  FEXCore::IR::IROp_EndBlock* End3 = nullptr;
  auto End3W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End3);
  End3->BlockHeader = B3W;

  Builder.LinkNext(B0W, B1W);
  Builder.LinkNext(B1W, B2W);
  Builder.LinkNext(B2W, B3W);
  Builder.LinkNext(Begin0W, Jmp0W);
  Builder.LinkNext(Jmp0W, End0W);
  Builder.LinkNext(Begin1W, Jmp1W);
  Builder.LinkNext(Jmp1W, End1W);
  Builder.LinkNext(Begin2W, Jmp2W);
  Builder.LinkNext(Jmp2W, End2W);
  Builder.LinkNext(Begin3W, Jmp3W);
  Builder.LinkNext(Jmp3W, End3W);
  Builder.LinkBlock(B0W, End0W);
  Builder.LinkBlock(B1W, End1W);
  Builder.LinkBlock(B2W, End2W);
  Builder.LinkBlock(B3W, End3W);

  const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(4, B0W), 0x100000ULL, false);
  const uint32_t BudgetOffset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget));
  std::vector<uint8_t> LoadBudget = {0x35, 0x02};
  auto EncOff = EncodeULEB128(BudgetOffset);
  LoadBudget.insert(LoadBudget.end(), EncOff.begin(), EncOff.end());
  // Only 1 prologue load of CooperativeDispatchBudget (no per-block loads in the loop).
  assert(CountPattern(Res.FunctionBody, LoadBudget) == 1);

  const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
  assert(!ModuleBytes.empty());
}

void TestDeferredSelfLoopTailFolding() {
  IRBuilder Builder;

  FEXCore::IR::IROp_CodeBlock* B0 = nullptr;
  auto B0W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B0);
  B0->GuestEntryOffset = 0;
  B0->EntryPoint = true;

  FEXCore::IR::IROp_CodeBlock* B1 = nullptr;
  auto B1W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B1);
  B1->GuestEntryOffset = 0x10;
  B1->GuestBlockBoundary = true;

  FEXCore::IR::IROp_CodeBlock* B2 = nullptr;
  auto B2W = Builder.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, 0, &B2);
  B2->GuestEntryOffset = 0x20;

  FEXCore::IR::IROp_BeginBlock* Begin0 = nullptr;
  auto Begin0W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin0);
  B0->Begin = Begin0W;
  FEXCore::IR::IROp_Jump* Jmp0 = nullptr;
  auto Jmp0W = Builder.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, 1, &Jmp0);
  Jmp0->TargetBlock = B1W;
  FEXCore::IR::IROp_EndBlock* End0 = nullptr;
  auto End0W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End0);
  End0->BlockHeader = B0W;

  FEXCore::IR::IROp_BeginBlock* Begin1 = nullptr;
  auto Begin1W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin1);
  B1->Begin = Begin1W;

  FEXCore::IR::IROp_LoadRegister* Rax = nullptr;
  auto RaxW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADREGISTER, FEXCore::IR::OpSize::i64Bit, 0, &Rax);
  Rax->Reg = FEXCore::X86State::REG_RAX;
  Rax->Class = FEXCore::IR::RegClass::GPRFixed;
  Rax->StaticOffset = 0;
  Rax->FlagOffset = 0;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + RaxW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RAX).Raw;

  FEXCore::IR::IROp_InlineConstant* Limit = nullptr;
  auto LimitW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &Limit);
  Limit->Constant = 64;

  FEXCore::IR::IROp_LoadRegister* Rcx = nullptr;
  auto RcxW = Builder.AppendOp(FEXCore::IR::IROps::OP_LOADREGISTER, FEXCore::IR::OpSize::i64Bit, 0, &Rcx);
  Rcx->Reg = FEXCore::X86State::REG_RCX;
  Rcx->Class = FEXCore::IR::RegClass::GPRFixed;
  Rcx->StaticOffset = 0;
  Rcx->FlagOffset = 0;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + RcxW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RCX).Raw;

  FEXCore::IR::IROp_Xor* AfXor = nullptr;
  auto AfXorW = Builder.AppendOp(FEXCore::IR::IROps::OP_XOR, FEXCore::IR::OpSize::i64Bit, 2, &AfXor);
  AfXor->Src1 = RaxW;
  AfXor->Src2 = LimitW;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + AfXorW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::AF_AS_GREG).Raw;

  FEXCore::IR::IROp_SubWithFlags* Sub = nullptr;
  auto SubW = Builder.AppendOp(FEXCore::IR::IROps::OP_SUBWITHFLAGS, FEXCore::IR::OpSize::i64Bit, 2, &Sub);
  Sub->Src1 = RaxW;
  Sub->Src2 = LimitW;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + SubW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::PF_AS_GREG).Raw;

  FEXCore::IR::IROp_StoreRegister* FlushRbx = nullptr;
  auto FlushRbxW = Builder.AppendOp(FEXCore::IR::IROps::OP_STOREREGISTER, FEXCore::IR::OpSize::i64Bit, 1, &FlushRbx);
  FlushRbx->Value = RcxW;
  FlushRbx->Reg = FEXCore::X86State::REG_RBX;
  FlushRbx->Class = FEXCore::IR::RegClass::GPRFixed;
  FlushRbx->StaticOffset = 0;
  FlushRbx->FlagOffset = 0;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + FlushRbxW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RBX).Raw;

  FEXCore::IR::IROp_StoreAF* StoreAF = nullptr;
  auto StoreAFW = Builder.AppendOp(FEXCore::IR::IROps::OP_STOREAF, FEXCore::IR::OpSize::i32Bit, 1, &StoreAF);
  StoreAF->Value = AfXorW;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + StoreAFW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::AF_AS_GREG).Raw;

  FEXCore::IR::IROp_StorePF* StorePF = nullptr;
  auto StorePFW = Builder.AppendOp(FEXCore::IR::IROps::OP_STOREPF, FEXCore::IR::OpSize::i32Bit, 1, &StorePF);
  StorePF->Value = SubW;
  reinterpret_cast<FEXCore::IR::OrderedNode*>(Builder.List.data() + StorePFW.NodeOffset)->Reg =
    FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::PF_AS_GREG).Raw;

  FEXCore::IR::IROp_CarryInvert* CarryInv = nullptr;
  auto CarryInvW = Builder.AppendOp(FEXCore::IR::IROps::OP_CARRYINVERT, FEXCore::IR::OpSize::iInvalid, 0, &CarryInv);

  FEXCore::IR::IROp_CondJump* Cond = nullptr;
  auto CondW = Builder.AppendOp(FEXCore::IR::IROps::OP_CONDJUMP, FEXCore::IR::OpSize::iInvalid, 4, &Cond);
  Cond->Cond = FEXCore::IR::CondClass::UGE;
  Cond->FromNZCV = true;
  Cond->CompareSize = FEXCore::IR::OpSize::iInvalid;
  Cond->TrueBlock = B1W;
  Cond->FalseBlock = B2W;

  FEXCore::IR::IROp_EndBlock* End1 = nullptr;
  auto End1W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End1);
  End1->BlockHeader = B1W;

  FEXCore::IR::IROp_BeginBlock* Begin2 = nullptr;
  auto Begin2W = Builder.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &Begin2);
  B2->Begin = Begin2W;
  FEXCore::IR::IROp_InlineConstant* ExitRIP = nullptr;
  auto ExitRIPW = Builder.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, 0, &ExitRIP);
  ExitRIP->Constant = 0x200000ULL;
  FEXCore::IR::IROp_ExitFunction* Exit2 = nullptr;
  auto Exit2W = Builder.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, 1, &Exit2);
  Exit2->NewRIP = ExitRIPW;
  Exit2->Hint = FEXCore::IR::BranchHint::None;
  FEXCore::IR::IROp_EndBlock* End2 = nullptr;
  auto End2W = Builder.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, 1, &End2);
  End2->BlockHeader = B2W;

  Builder.LinkNext(B0W, B1W);
  Builder.LinkNext(B1W, B2W);
  Builder.LinkNext(Begin0W, Jmp0W);
  Builder.LinkNext(Jmp0W, End0W);
  Builder.LinkNext(Begin1W, RaxW);
  Builder.LinkNext(RaxW, LimitW);
  Builder.LinkNext(LimitW, RcxW);
  Builder.LinkNext(RcxW, AfXorW);
  Builder.LinkNext(AfXorW, SubW);
  Builder.LinkNext(SubW, FlushRbxW);
  Builder.LinkNext(FlushRbxW, StoreAFW);
  Builder.LinkNext(StoreAFW, StorePFW);
  Builder.LinkNext(StorePFW, CarryInvW);
  Builder.LinkNext(CarryInvW, CondW);
  Builder.LinkNext(CondW, End1W);
  Builder.LinkNext(Begin2W, ExitRIPW);
  Builder.LinkNext(ExitRIPW, Exit2W);
  Builder.LinkNext(Exit2W, End2W);
  Builder.LinkBlock(B0W, End0W);
  Builder.LinkBlock(B1W, End1W);
  Builder.LinkBlock(B2W, End2W);

  const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(3, B0W), 0x100000ULL, false);
  const auto ModuleBytes = BuildValidatableModule(Res.FunctionBody);
  assert(!ModuleBytes.empty());

  // With CarryInvert + UGE, the hot loop branch must emit I64LtU (0x54) rather than only NZCV extraction.
  const std::vector<uint8_t> I64Const64LtU = {0x42, 0xC0, 0x00, 0x54}; // i64.const 64 (SLEB128 0xC0 0x00); i64.lt_u
  assert(CountPattern(Res.FunctionBody, I64Const64LtU) == 1);
}

void TestDirectFunctionBaseIndexPreservesIndices() {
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
  C0->Constant = 0x200000ULL;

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
  Imports.ResolveTailTarget = 6;
  Imports.TailBlockType = 0;
  Imports.DirectFunctionBaseIndex = 7;

  const auto Res = FEXCore::CPU::CompileWasm64IR(Builder.View(1, B0W), 0x100000ULL, false, std::nullopt, Imports);
  assert(Res.UsedImports.size() == 1);
  assert(Res.UsedImports[0] == 6);
  // DirectFunctionBaseIndex must preserve global import index 6 (`call 6` = 0x10 0x06) instead of remapping to 0.
  assert(FindPattern(Res.FunctionBody, {0x10, 0x06}) != static_cast<size_t>(-1));
  assert(FindPattern(Res.FunctionBody, {0x10, 0x00}) == static_cast<size_t>(-1));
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
  TestCompat32AddressSizeBlock();
  TestRepMovsMaterializesDirectionFlag();
  TestIntraFunctionExitShortCircuit();
  TestConstantRaxSyscallSpecialization();
  TestLocalBudgetInLoop();
  TestDeferredSelfLoopTailFolding();
  TestDirectFunctionBaseIndexPreservesIndices();
  std::puts("TestStepAIR: all pass");
  return 0;
}
