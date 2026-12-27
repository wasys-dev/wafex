// SPDX-License-Identifier: MIT
// Opt-in production harness linked directly against WafexGuestIR
// (real Source/Interface/Core/JIT/ScalarLoopOps.cpp + VectorFillBurst.h).
// Build & run via scripts/test-optin-vector-fill-prod.sh.

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/JIT/ScalarLoopOps.h"
#include "Interface/Core/JIT/VectorFillBurst.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <CodeEmitter/Types.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/IR/IR.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

namespace {

#define CHECK(cond)                                                                       \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::fprintf(stderr, "FAIL TestVectorFillBurstProd:%d: %s\n", __LINE__, #cond);     \
      return 1;                                                                           \
    }                                                                                     \
    ++Checks;                                                                             \
  } while (0)

fextl::vector<CodeEmitter::ValType> MakeProdLocals() {
  using CodeEmitter::ValType;
  using namespace FEXCore::CPU::Wasm64;
  fextl::vector<ValType> Locals(WasmDeferredCondBoolLocal + 1 - WasmGPRLocalBase, ValType::I64);
  std::fill(Locals.begin() + (WasmFPRLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmMemFastAddrLocal - WasmGPRLocalBase), ValType::V128);
  Locals[WasmMemFastVecLocal - WasmGPRLocalBase] = ValType::V128;
  Locals[WasmNZCVLocal - WasmGPRLocalBase] = ValType::I32;
  Locals[WasmMemFastPtr32Local - WasmGPRLocalBase] = ValType::I32;
  Locals[WasmDeferredCondBoolLocal - WasmGPRLocalBase] = ValType::I32;
  std::fill(Locals.begin() + (WasmExtVecLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmExtVecLocalBase + GuestExtVecCount - WasmGPRLocalBase), ValType::V128);
  return Locals;
}

struct SyntheticIR {
  std::vector<uint8_t> Data;
  std::vector<uint8_t> List;
  FEXCore::IR::OrderedNodeWrapper HdrWrap {};

  static size_t Align8(size_t V) noexcept { return (V + 7U) & ~size_t {7}; }

  void InitHeader() {
    Data.clear();
    Data.reserve(65536);
    List.clear();
    List.reserve(65536);
    List.resize(sizeof(FEXCore::IR::OrderedNode), 0); // node 0 sentinel
    FEXCore::IR::IROp_IRHeader* Hdr = nullptr;
    HdrWrap = AppendOp(FEXCore::IR::IROps::OP_IRHEADER, FEXCore::IR::OpSize::iInvalid, &Hdr);
  }

  template <typename T>
  FEXCore::IR::OrderedNodeWrapper AppendOp(FEXCore::IR::IROps Op, FEXCore::IR::OpSize Size, T** OutOp,
                                           std::optional<FEXCore::IR::PhysicalRegister> DestReg = std::nullopt) {
    const size_t OpSizeBytes = Align8(sizeof(T));
    const size_t Offset = Data.size();
    Data.resize(Offset + OpSizeBytes, 0);
    auto* Hdr = reinterpret_cast<FEXCore::IR::IROp_Header*>(Data.data() + Offset);
    Hdr->Op = Op;
    Hdr->Size = Size;
    Hdr->ElementSize = Size;

    const size_t NodeOffset = List.size();
    List.resize(NodeOffset + sizeof(FEXCore::IR::OrderedNode), 0);
    auto* Node = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + NodeOffset);
    Node->Header.Value.SetOffset(0, static_cast<uint32_t>(Offset));
    if (DestReg.has_value()) {
      Node->Reg = DestReg->Raw;
    }
    *OutOp = reinterpret_cast<T*>(Data.data() + Offset);
    FEXCore::IR::OrderedNodeWrapper Wrap {};
    Wrap.SetOffset(0, static_cast<uint32_t>(NodeOffset));
    return Wrap;
  }

  void LinkNext(FEXCore::IR::OrderedNodeWrapper PrevWrap, FEXCore::IR::OrderedNodeWrapper NextWrap) {
    auto* Prev = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + PrevWrap.NodeOffset);
    Prev->Header.Next = NextWrap;
  }

  void LinkBlock(FEXCore::IR::OrderedNodeWrapper BlockWrap,
                 FEXCore::IR::OrderedNodeWrapper BeginWrap,
                 FEXCore::IR::OrderedNodeWrapper LastWrap) {
    auto* BlockNode = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + BlockWrap.NodeOffset);
    auto* BlockOp = reinterpret_cast<FEXCore::IR::IROp_CodeBlock*>(Data.data() + BlockNode->Header.Value.NodeOffset);
    BlockOp->Begin = BeginWrap;
    BlockOp->Last = LastWrap;
  }

  FEXCore::IR::IRListView View(FEXCore::IR::OrderedNodeWrapper FirstBlock) {
    auto* HdrNode = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + HdrWrap.NodeOffset);
    auto* Hdr = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(Data.data() + HdrNode->Header.Value.NodeOffset);
    Hdr->BlockCount = 1;
    Hdr->PostRA = true;
    Hdr->Blocks = FirstBlock;
    return FEXCore::IR::IRListView(Data.data(), List.data(), Data.size(), List.size());
  }
};

struct FillLoopCase {
  std::vector<int64_t> StoreOffsets;
  bool EmitAlign16 {false};
};

std::vector<uint8_t> ExtractBodyCode(const CodeEmitter::WasmFunctionBody& Body) {
  auto ReadULEB = [&](size_t& Pos, uint64_t& Out) -> bool {
    Out = 0;
    unsigned Shift = 0;
    while (Pos < Body.Size && Shift < 64) {
      const uint8_t B = Body.Data[Pos++];
      Out |= static_cast<uint64_t>(B & 0x7FU) << Shift;
      if ((B & 0x80U) == 0U) return true;
      Shift += 7U;
    }
    return false;
  };
  size_t Pos = 0;
  uint64_t NumRuns = 0;
  if (!ReadULEB(Pos, NumRuns)) return {};
  for (uint64_t I = 0; I < NumRuns; ++I) {
    uint64_t RunCount = 0;
    if (!ReadULEB(Pos, RunCount) || Pos >= Body.Size) return {};
    ++Pos; // valtype byte
  }
  if (Pos > Body.Size) return {};
  return std::vector<uint8_t>(Body.Data + Pos, Body.Data + Body.Size);
}

void AppendULEB128(std::vector<uint8_t>& Out, uint64_t Value) {
  do {
    uint8_t Byte = static_cast<uint8_t>(Value & 0x7FU);
    Value >>= 7U;
    if (Value != 0U) Byte |= 0x80U;
    Out.push_back(Byte);
  } while (Value != 0U);
}

void AppendSLEB128(std::vector<uint8_t>& Out, int64_t Value) {
  bool More = true;
  while (More) {
    uint8_t Byte = static_cast<uint8_t>(Value & 0x7F);
    Value >>= 7;
    const bool Done = ((Value == 0 && (Byte & 0x40U) == 0U) ||
                       (Value == -1 && (Byte & 0x40U) != 0U));
    if (!Done) Byte |= 0x80U;
    Out.push_back(Byte);
    More = !Done;
  }
}

size_t FindSeq(std::span<const uint8_t> Haystack, const std::vector<uint8_t>& Needle, size_t Start = 0) {
  if (Needle.empty() || Start + Needle.size() > Haystack.size()) return static_cast<size_t>(-1);
  for (size_t I = Start; I + Needle.size() <= Haystack.size(); ++I) {
    if (std::memcmp(Haystack.data() + I, Needle.data(), Needle.size()) == 0) {
      return I;
    }
  }
  return static_cast<size_t>(-1);
}

std::vector<uint8_t> RunEmitVectorFillPrefix(const FillLoopCase& Case) {
  using namespace FEXCore::CPU::Wasm64;
  using FEXCore::IR::OpSize;
  using FEXCore::IR::OrderedNodeWrapper;
  using FEXCore::IR::PhysicalRegister;
  using FEXCore::IR::RegClass;

  const PhysicalRegister DstReg(RegClass::GPRFixed, 0);  // RAX
  const PhysicalRegister CtrlReg(RegClass::GPRFixed, 1); // RCX
  const PhysicalRegister FillXmm(RegClass::FPR, 0);      // XMM0
  const uint64_t StrideBytes = static_cast<uint64_t>(Case.StoreOffsets.size()) * kVecFillWidth;

  SyntheticIR B;
  B.InitHeader();

  FEXCore::IR::IROp_CodeBlock* BlockOp = nullptr;
  const auto BlockW = B.AppendOp(FEXCore::IR::OP_CODEBLOCK, OpSize::iInvalid, &BlockOp);
  BlockOp->EntryPoint = true;
  BlockOp->GuestBlockBoundary = true;

  FEXCore::IR::IROp_BeginBlock* BeginOp = nullptr;
  auto PrevW = B.AppendOp(FEXCore::IR::OP_BEGINBLOCK, OpSize::iInvalid, &BeginOp);
  const auto BeginW = PrevW;

  auto Chain = [&](OrderedNodeWrapper W) {
    B.LinkNext(PrevW, W);
    PrevW = W;
  };

  if (Case.EmitAlign16) {
    FEXCore::IR::IROp_WasmCheckAlignment* Al = nullptr;
    const auto AlW = B.AppendOp(FEXCore::IR::OP_WASMCHECKALIGNMENT, OpSize::iInvalid, &Al);
    Al->Addr = OrderedNodeWrapper::FromImmediate(DstReg.Raw);
    Al->Alignment = 16;
    Chain(AlW);
  }

  for (int64_t Off : Case.StoreOffsets) {
    FEXCore::IR::IROp_Constant* OffOp = nullptr;
    const auto OffW = B.AppendOp(FEXCore::IR::OP_CONSTANT, OpSize::i64Bit, &OffOp);
    OffOp->Constant = static_cast<uint64_t>(Off);
    Chain(OffW);

    FEXCore::IR::IROp_StoreMem* St = nullptr;
    const auto StW = B.AppendOp(FEXCore::IR::OP_STOREMEM, OpSize::i128Bit, &St);
    St->Class = RegClass::FPR;
    St->Value = OrderedNodeWrapper::FromImmediate(FillXmm.Raw);
    St->Addr = OrderedNodeWrapper::FromImmediate(DstReg.Raw);
    St->Offset = OffW;
    St->Align = OpSize::i8Bit;
    St->OffsetType = FEXCore::IR::MemOffsetType::SXTX;
    St->OffsetScale = 1;
    Chain(StW);
  }

  FEXCore::IR::IROp_Constant* StrideOp = nullptr;
  const auto StrideW = B.AppendOp(FEXCore::IR::OP_CONSTANT, OpSize::i64Bit, &StrideOp);
  StrideOp->Constant = StrideBytes;
  Chain(StrideW);

  FEXCore::IR::IROp_Add* AddOp = nullptr;
  const auto AddW = B.AppendOp(FEXCore::IR::OP_ADD, OpSize::i64Bit, &AddOp, DstReg);
  AddOp->Src1 = OrderedNodeWrapper::FromImmediate(DstReg.Raw);
  AddOp->Src2 = StrideW;
  Chain(AddW);

  FEXCore::IR::IROp_SubWithFlags* SubOp = nullptr;
  const auto SubW = B.AppendOp(FEXCore::IR::OP_SUBWITHFLAGS, OpSize::i64Bit, &SubOp, CtrlReg);
  SubOp->Src1 = OrderedNodeWrapper::FromImmediate(CtrlReg.Raw);
  SubOp->Src2 = StrideW;
  Chain(SubW);

  FEXCore::IR::IROp_CondJump* JmpOp = nullptr;
  const auto JmpW = B.AppendOp(FEXCore::IR::OP_CONDJUMP, OpSize::iInvalid, &JmpOp);
  JmpOp->Cond = FEXCore::IR::CondClass::NEQ;
  JmpOp->FromNZCV = true;
  JmpOp->TrueBlock = BlockW;
  Chain(JmpW);

  FEXCore::IR::IROp_EndBlock* EndOp = nullptr;
  const auto EndW = B.AppendOp(FEXCore::IR::OP_ENDBLOCK, OpSize::iInvalid, &EndOp);
  EndOp->BlockHeader = BlockW;
  Chain(EndW);
  B.LinkBlock(BlockW, BeginW, EndW);

  FEXCore::IR::IRListView View = B.View(BlockW);
  const fextl::vector<CodeEmitter::ValType> Params {CodeEmitter::ValType::I64};
  CodeEmitter::FunctionEmitter Fn(Params, MakeProdLocals());
  BlockIndexMap Blocks;
  WasmFastMemTracker FastMem;

  LoweringContext Ctx {Fn, View, 0x400000ULL, std::nullopt, Blocks};
  Ctx.FastMem = &FastMem;
  Ctx.HasHoistedPageCache = true;
  Ctx.HasLocalBudget = true;
  Ctx.GuestAddressSize = OpSize::i64Bit;
  Ctx.CurrentBlockGuestInsns = 6;

  EmitVectorFillBurstLoopPrefix(Ctx, View.GetNode(BlockW));
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return ExtractBodyCode(Body);
}

std::vector<uint8_t> MakeUnderflowGuardSeq() {
  using namespace CodeEmitter::Wasm;
  std::vector<uint8_t> Seq {I64Const};
  AppendSLEB128(Seq, static_cast<int64_t>(FEXCore::CPU::Wasm64::kVecFillPageSize));
  Seq.push_back(I64LtU);
  Seq.push_back(BrIf);
  Seq.push_back(0x00U);
  return Seq;
}

std::vector<uint8_t> MakeWrapGuardSeq(int64_t DstBaseOffset) {
  using namespace CodeEmitter::Wasm;
  std::vector<uint8_t> Seq {I64Const};
  AppendSLEB128(Seq, static_cast<int64_t>(UINT64_MAX - static_cast<uint64_t>(DstBaseOffset)));
  Seq.push_back(I64GtU);
  Seq.push_back(BrIf);
  Seq.push_back(0x00U);
  return Seq;
}

std::vector<uint8_t> MakeAlign16GuardSeq() {
  using namespace CodeEmitter::Wasm;
  return {I64Const, 0x0FU, I64And, I64Eqz, I32Eqz, BrIf, 0x00U};
}

std::vector<uint8_t> MakePfWritePermLoadSeq() {
  using namespace CodeEmitter::Wasm;
  using FEXCore::CPU::Wasm64::WasmMemoryPageCache;
  using FEXCore::CPU::Wasm64::WasmMemoryPageCacheEntry;
  std::vector<uint8_t> Seq {I64Load, 0x03U};
  AppendULEB128(Seq, offsetof(WasmMemoryPageCache, Entries) + offsetof(WasmMemoryPageCacheEntry, Perms));
  return Seq;
}

std::vector<uint8_t> MakeV128StorePrefixSeq() {
  std::vector<uint8_t> Seq {CodeEmitter::Wasm::SIMD::Prefix};
  AppendULEB128(Seq, CodeEmitter::Wasm::SIMD::V128Store);
  return Seq;
}

} // namespace

int main() {
  using namespace FEXCore::CPU::Wasm64;
  int Checks = 0;

  constexpr size_t kNoPos = static_cast<size_t>(-1);
  const auto UnderflowGuard = MakeUnderflowGuardSeq();
  const auto WrapGuardPlus8 = MakeWrapGuardSeq(8);
  const auto Align16Guard = MakeAlign16GuardSeq();
  const std::vector<uint8_t> PageLoop {CodeEmitter::Wasm::Loop, 0x40U};
  const auto PfWritePermLoad = MakePfWritePermLoadSeq();
  const auto V128StoreOp = MakeV128StorePrefixSeq();

  // Baseline: rejected out-of-range case emits only the trailing FunctionEmitter::Finish() End opcode.
  const auto RejectedPlus144 = RunEmitVectorFillPrefix({{144, 160, 176, 192}, false});
  const auto RejectedMinus144 = RunEmitVectorFillPrefix({{-144, -128, -112, -96}, false});
  const auto RejectedNonContig = RunEmitVectorFillPrefix({{0, 32}, false});
  const auto RejectedPlus8Aligned = RunEmitVectorFillPrefix({{8, 24, 40, 56}, true});
  CHECK(RejectedPlus144.size() == 1 && RejectedPlus144[0] == CodeEmitter::Wasm::End);
  CHECK(RejectedMinus144.size() == 1 && RejectedMinus144[0] == CodeEmitter::Wasm::End);
  CHECK(RejectedNonContig.size() == 1 && RejectedNonContig[0] == CodeEmitter::Wasm::End);
  CHECK(RejectedPlus8Aligned.size() == 1 && RejectedPlus8Aligned[0] == CodeEmitter::Wasm::End);

  // (a) Real EmitVectorFillBurstLoopPrefix accepts DstBaseOffset = +8 on unaligned MOVDQU loop.
  const auto Plus8Unaligned = RunEmitVectorFillPrefix({{8, 24, 40, 56}, false});
  CHECK(Plus8Unaligned.size() > 1);
  const size_t P8Under = FindSeq(Plus8Unaligned, UnderflowGuard);
  const size_t P8Wrap = FindSeq(Plus8Unaligned, WrapGuardPlus8);
  const size_t P8Align = FindSeq(Plus8Unaligned, Align16Guard);
  const size_t P8Loop = FindSeq(Plus8Unaligned, PageLoop);
  const size_t P8Pf = FindSeq(Plus8Unaligned, PfWritePermLoad);
  const size_t P8Store = FindSeq(Plus8Unaligned, V128StoreOp);
  CHECK(P8Under != kNoPos && P8Wrap != kNoPos && P8Loop != kNoPos && P8Pf != kNoPos && P8Store != kNoPos);
  CHECK(P8Align == kNoPos); // Unaligned MOVDQU must never emit a spurious #GP guard.
  CHECK(P8Under < P8Wrap && P8Wrap < P8Loop && P8Loop < P8Pf && P8Pf < P8Store);

  // (a)+(c) Real EmitVectorFillBurstLoopPrefix accepts DstBaseOffset = -16 aligned (MOVDQA)
  //         and strictly orders: underflow < #GP align16 < $page_loop < #PF (Perms&2) < V128Store.
  const auto Minus16Aligned = RunEmitVectorFillPrefix({{-16, 0, 16, 32}, true});
  CHECK(Minus16Aligned.size() > 1);
  const size_t M16AUnder = FindSeq(Minus16Aligned, UnderflowGuard);
  const size_t M16AAlign = FindSeq(Minus16Aligned, Align16Guard);
  const size_t M16ALoop = FindSeq(Minus16Aligned, PageLoop);
  const size_t M16APf = FindSeq(Minus16Aligned, PfWritePermLoad);
  const size_t M16AStore = FindSeq(Minus16Aligned, V128StoreOp);
  CHECK(M16AUnder != kNoPos && M16AAlign != kNoPos && M16ALoop != kNoPos && M16APf != kNoPos && M16AStore != kNoPos);
  CHECK(M16AUnder < M16AAlign && M16AAlign < M16ALoop && M16ALoop < M16APf && M16APf < M16AStore);

  // (a) Real EmitVectorFillBurstLoopPrefix accepts DstBaseOffset = -16 unaligned (MOVDQU).
  const auto Minus16Unaligned = RunEmitVectorFillPrefix({{-16, 0, 16, 32}, false});
  CHECK(Minus16Unaligned.size() > 1);
  const size_t M16UUnder = FindSeq(Minus16Unaligned, UnderflowGuard);
  const size_t M16UAlign = FindSeq(Minus16Unaligned, Align16Guard);
  const size_t M16ULoop = FindSeq(Minus16Unaligned, PageLoop);
  const size_t M16UPf = FindSeq(Minus16Unaligned, PfWritePermLoad);
  const size_t M16UStore = FindSeq(Minus16Unaligned, V128StoreOp);
  CHECK(M16UUnder != kNoPos && M16ULoop != kNoPos && M16UPf != kNoPos && M16UStore != kNoPos);
  CHECK(M16UAlign == kNoPos);
  CHECK(M16UUnder < M16ULoop && M16ULoop < M16UPf && M16UPf < M16UStore);

  std::printf("VECFILL_PROD_PREFIX plus8_unaligned_bytes=%zu minus16_aligned_bytes=%zu minus16_unaligned_bytes=%zu\n",
              Plus8Unaligned.size(), Minus16Aligned.size(), Minus16Unaligned.size());

  // (b)+(c) Direct production VectorFillBurst.h contract checks (wrap, underflow, bounds, #GP-before-#PF, Perms&2).
  constexpr uint64_t PG = 0x10000ULL;
  constexpr uint64_t TAG = (1ULL << 32) | 1ULL;
  constexpr uint64_t WO_EP = (1ULL << 32) | 2ULL;
  constexpr uint64_t RW_EP = (1ULL << 32) | 3ULL;
  constexpr uint64_t RO_EP = (1ULL << 32) | 1ULL;
  constexpr uint64_t STALE_EP = (2ULL << 32) | 2ULL;

  VectorFillBurstPlan Plan {};
  Plan.NumOps = 4;
  Plan.StrideBytes = 64;
  Plan.InsnsPerIter = 6;
  Plan.DstBaseLocal = 2;
  Plan.CtrlLocal = 3;
  Plan.Stores = {{{0, 10}, {16, 10}, {32, 10}, {48, 10}}};
  Plan.DstBaseOffset = 8;
  CHECK(ValidateVectorFillBurstPlan(Plan));
  Plan.DstBaseOffset = -16;
  CHECK(ValidateVectorFillBurstPlan(Plan));
  Plan.DstBaseOffset = 144;
  CHECK(!ValidateVectorFillBurstPlan(Plan));
  Plan.DstBaseOffset = -144;
  CHECK(!ValidateVectorFillBurstPlan(Plan));
  Plan.DstBaseOffset = 0;
  Plan.Stores[1].Offset = 32;
  CHECK(!ValidateVectorFillBurstPlan(Plan));

  CHECK(ComputeVectorFillBurstIters(PG + 0x108, 256, 1000, 64, 6, PG, WO_EP, TAG, false, true, 8) == 3ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, WO_EP, TAG, false, true, 8) == 3ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x110, 256, 1000, 64, 6, PG, RW_EP, TAG, true, true, -16) == 3ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x110, 256, 1000, 64, 6, PG, RO_EP, TAG, true, true, -16) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x110, 256, 1000, 64, 6, PG, STALE_EP, TAG, true, true, -16) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, WO_EP, TAG, true, true, 8) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, RO_EP, TAG, true, true, 8) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, WO_EP, TAG, false, true, 144) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, WO_EP, TAG, false, true, -144) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(UINT64_MAX - 4ULL, 256, 1000, 64, 6, PG, WO_EP, TAG, false, true, 8) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(0x008ULL, 256, 1000, 64, 6, 0x1000ULL, WO_EP, TAG, false, true, -16) == 0ULL);

  std::printf("PASS [TestVectorFillBurstProd] checks=%d\n", Checks);
  return 0;
}
