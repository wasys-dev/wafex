// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "CompilePhaseProfile.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#include "Runtime/SnapshotFrame.h"
#endif
#include "Interface/Core/Helpers/SoftFloatUnary.h"
#include "ScalarLoopOps.h"
#include "SingleStepOps.h"
#include "VectorState.h"
#include "Interface/Core/Runtime/FastSyscallContext.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/TailCache.h"

#include <algorithm>
#include <cstring>
#include <signal.h>
#include <span>

namespace FEXCore::CPU::Wasm64 {
using OpPair = std::pair<IR::Ref, const IR::IROp_Header*>;

[[nodiscard]] inline bool IsBlockTerminator(IR::IROps Op) noexcept {
  return Op == IR::IROps::OP_JUMP || Op == IR::IROps::OP_CONDJUMP ||
         Op == IR::IROps::OP_EXITFUNCTION || Op == IR::IROps::OP_BREAK ||
         Op == IR::IROps::OP_CALLBACKRETURN || Op == IR::IROps::OP_SYSCALL ||
         Op == IR::IROps::OP_WASMSYSCALL || Op == IR::IROps::OP_CPUID;
}

struct CompileBlockScratch {
  IR::Ref Node;
  IR::NodeID NodeID;
  const IR::IROp_CodeBlock* Header;
  const IR::IROp_Header* SelfLoopBranch {};
  uint32_t OpStart {0};
  uint32_t OpFullLen {0};
  uint32_t OpTermLen {0};
  IR::Ref TermNode {nullptr};
  IR::IROps TermOp {IR::IROps::OP_DUMMY};
  int32_t TermSyscallNextBlock {-1};
  bool TermExitHasConstRIP {false};
};

// H2 W264b: Hoisted POD scratch structs for IR_emit_blocks_and_ops pre-scans.
#if defined(WAFEX_SNAPSHOT_COMPILER)
struct WasmXSaveEntryProbe {
  IR::Ref TriggerNode {};
  bool AfterNode = false;
  bool DynamicAvxBit2 = false;
  uint32_t StaticSpan = 520;
  IR::OrderedNodeWrapper BaseAddr {};
  IR::OrderedNodeWrapper MaskSrc {};
};
struct WasmSplitStoreSpanProbe {
  IR::Ref FirstStore {};
  IR::OrderedNodeWrapper Base {};
  int64_t MinOff = 0;
  uint32_t SpanWidth = 0;
};
struct WasmSplitStoreGroupAccum {
  IR::NodeID BaseID {};
  IR::OrderedNodeWrapper Base {};
  IR::Ref FirstStore {};
  int64_t MinOff = 0;
  int64_t MaxEnd = 0;
  uint32_t Count = 0;
};
struct WasmMaskedStorePairInfo {
  IR::Ref LowStore {};
  IR::Ref HighStore {};
  const IR::IROp_Header* HighOp {nullptr};
};
struct WasmMaskedLoadPairInfo {
  IR::Ref LowLoad {};
  IR::Ref HighLoad {};
};
#endif

struct CompileScratch {
  static constexpr uint32_t kInvalidBlock = std::numeric_limits<uint32_t>::max();
  static constexpr size_t kDenseLimit = 65536;
  static constexpr size_t kVecCapLimit = 65536;

  fextl::vector<OpPair> AllOps;
  fextl::vector<uint8_t> DeadFlagSkip;
  fextl::vector<uint8_t> SpanSkipSnapshot;
  fextl::vector<uint8_t> DeadFlagDowngrade;
  fextl::vector<std::pair<uint32_t, uint64_t>> NodeConstVec;
  fextl::vector<uint32_t> DenseBlockMap;
  fextl::vector<uint32_t> PopulatedBlockIDs;
  fextl::unordered_map<uint32_t, uint32_t> SparseBlockMap;

  // C1 W120: reusable per-compile vectors (avoids ~20 musl malloc/free calls/block)
  fextl::vector<CompileBlockScratch> Blocks;
  fextl::vector<CompileBlockScratch> ReorderedBlocks;
  fextl::vector<uint32_t> JumpInDegree;
  fextl::vector<std::pair<int32_t, int32_t>> DirectSuccs;
  fextl::vector<uint8_t> HasIndirectNoneExit;
  fextl::vector<uint32_t> DagOffsets;
  fextl::vector<uint32_t> DagEdges;
  fextl::vector<uint32_t> DagCursor;
  fextl::vector<uint32_t> DagInDeg;
  fextl::vector<uint32_t> DagSorted;
  fextl::vector<uint32_t> DagQueue;
  fextl::vector<uint8_t> DagEmitted;
  fextl::vector<uint8_t> BlockReadsIncomingR11;
  fextl::vector<uint8_t> NeedsLoopBudgetCheck;
  fextl::vector<uint64_t> BlockOwnerRIP;
  fextl::vector<uint64_t> BlockFirstMarkerRIP;
  fextl::vector<uint32_t> BlockGuestInsnCount;
  fextl::vector<std::optional<uint32_t>> UncondSucc;
  fextl::vector<std::optional<uint64_t>> ExitConstRIPs;
  fextl::vector<uint32_t> BlockMemOpCount;
  // H2 W264b: pre-scan guard flags & hoisted IR_emit_blocks_and_ops vectors
  fextl::vector<uint32_t> BlockStoreOpCount;
  fextl::vector<uint8_t> BlockHasMaskedVecOp;
  fextl::vector<uint8_t> BlockHasNZCVSelect;
  fextl::vector<uint8_t> BlockHasFlagOp;
  fextl::vector<uint8_t> BlockHasShiftOp;
  fextl::vector<uint8_t> BlockHasLoadContext;
  fextl::vector<uint32_t> BlockPredCount;
  fextl::vector<uint32_t> TempGPRLiveOut;
  fextl::vector<size_t> SelfReturnCallRelocs;
  fextl::vector<size_t> TailProbeRelocs;
  // Z2 W556: Hoisted from stray function-local thread_local vectors (cuts TLS guards).
  fextl::vector<uint64_t> GuestEntries;
  fextl::vector<LoweringContext::EntryPointTarget> EntryPointTargets;
  fextl::vector<uint64_t> ExtraCodePages;
  fextl::vector<size_t> ColdRetRelocs;
  fextl::vector<uint8_t> IsRmwPairedLoad;
  fextl::vector<uint8_t> IsColdReplayProducer;
  bool MruSavedDirty = false;
  fextl::vector<std::optional<LoweringContext::FusedNZCVSelectInfo>> FusedNZCVSelects;
  // H2 W268: hoist remaining per-block and per-region IR_emit_blocks_and_ops scratch vectors
  fextl::vector<uint32_t> LiveAfterGpr;
  fextl::vector<int8_t> ElideExtLoad;
  fextl::vector<GuestRegisterMask> BlockDirtyRegisters;
  fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>> BlockReturnTargets;
  fextl::vector<int32_t> InternalExitTarget;
  fextl::vector<GuestRegisterMask> ReachDirtyRegisters;
  fextl::vector<uint8_t> BlockInLoop;
  fextl::vector<uint32_t> MaxPathFrom;
  fextl::vector<uint8_t> FlagsLiveIn;
  fextl::vector<uint8_t> FlagsLiveInIgnoringReturnExit;
  fextl::vector<uint32_t> NonZeroDispatchTargets;
  fextl::vector<uint32_t> AllDispatchTargets;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  fextl::vector<WasmXSaveEntryProbe> XSaveEntryProbes;
  fextl::vector<WasmSplitStoreSpanProbe> SplitStoreProbes;
  fextl::vector<WasmSplitStoreGroupAccum> SplitStoreGroups;
  fextl::vector<WasmMaskedStorePairInfo> MaskedStorePairs;
  fextl::vector<IR::Ref> MaskedStorePairedHighs;
  fextl::vector<WasmMaskedLoadPairInfo> MaskedLoadPairs;
  fextl::vector<IR::NodeID> StoreInterveningDefs;
#endif

  template<typename Vec>
  static void ResetVec(Vec& V) {
    if (V.capacity() > kVecCapLimit) {
      Vec().swap(V);
    } else {
      V.clear();
    }
  }

  static void ClearIfNonEmpty(auto& V) {
    if (!V.empty()) {
      V.clear();
    }
  }

  void BeginCompile() {
    // Z2 W556: Only run full kVecCapLimit swap checks after a large compile (>1024 blocks or >8192 ops).
    // On the 99.9% common path, skip clears for the 15 vectors unconditionally overwritten by assign()
    // before first read, and skip empty vectors without touching capacity/swap paths.
    const bool Large = AllOps.size() > 8192 || Blocks.size() > 1024;
    if (AllOps.capacity() > (1u << 20)) {
      fextl::vector<OpPair>().swap(AllOps);
    } else if (!AllOps.empty()) {
      AllOps.clear();
    }
    ClearIfNonEmpty(DeadFlagSkip);
    ClearIfNonEmpty(DeadFlagDowngrade);
    ClearIfNonEmpty(NodeConstVec);
    if (__builtin_expect(!Large, 1)) {
      ClearIfNonEmpty(Blocks);
      ClearIfNonEmpty(ReorderedBlocks);
      ClearIfNonEmpty(JumpInDegree);
      ClearIfNonEmpty(DirectSuccs);
      ClearIfNonEmpty(HasIndirectNoneExit);
      ClearIfNonEmpty(DagOffsets);
      ClearIfNonEmpty(DagEdges);
      ClearIfNonEmpty(DagCursor);
      ClearIfNonEmpty(DagInDeg);
      ClearIfNonEmpty(DagSorted);
      ClearIfNonEmpty(DagQueue);
      ClearIfNonEmpty(DagEmitted);
      ClearIfNonEmpty(BlockReadsIncomingR11);
      ClearIfNonEmpty(ExitConstRIPs);
      ClearIfNonEmpty(BlockPredCount);
      ClearIfNonEmpty(TempGPRLiveOut);
      ClearIfNonEmpty(SelfReturnCallRelocs);
      ClearIfNonEmpty(TailProbeRelocs);
      ClearIfNonEmpty(GuestEntries);
      ClearIfNonEmpty(EntryPointTargets);
      ClearIfNonEmpty(ExtraCodePages);
      ClearIfNonEmpty(ColdRetRelocs);
      ClearIfNonEmpty(FusedNZCVSelects);
      ClearIfNonEmpty(LiveAfterGpr);
      ClearIfNonEmpty(ElideExtLoad);
      ClearIfNonEmpty(ReachDirtyRegisters);
      ClearIfNonEmpty(BlockInLoop);
      ClearIfNonEmpty(MaxPathFrom);
      ClearIfNonEmpty(FlagsLiveInIgnoringReturnExit);
      ClearIfNonEmpty(NonZeroDispatchTargets);
      ClearIfNonEmpty(AllDispatchTargets);
#if defined(WAFEX_SNAPSHOT_COMPILER)
      ClearIfNonEmpty(XSaveEntryProbes);
      ClearIfNonEmpty(SplitStoreProbes);
      ClearIfNonEmpty(SplitStoreGroups);
      ClearIfNonEmpty(MaskedStorePairs);
      ClearIfNonEmpty(MaskedStorePairedHighs);
      ClearIfNonEmpty(MaskedLoadPairs);
      ClearIfNonEmpty(StoreInterveningDefs);
#endif
      return;
    }
    ResetVec(Blocks);
    ResetVec(ReorderedBlocks);
    ResetVec(JumpInDegree);
    ResetVec(DirectSuccs);
    ResetVec(HasIndirectNoneExit);
    ResetVec(DagOffsets);
    ResetVec(DagEdges);
    ResetVec(DagCursor);
    ResetVec(DagInDeg);
    ResetVec(DagSorted);
    ResetVec(DagQueue);
    ResetVec(DagEmitted);
    ResetVec(BlockReadsIncomingR11);
    ResetVec(NeedsLoopBudgetCheck);
    ResetVec(BlockOwnerRIP);
    ResetVec(BlockFirstMarkerRIP);
    ResetVec(BlockGuestInsnCount);
    ResetVec(UncondSucc);
    ResetVec(ExitConstRIPs);
    ResetVec(BlockMemOpCount);
    ResetVec(BlockStoreOpCount);
    ResetVec(BlockHasMaskedVecOp);
    ResetVec(BlockHasNZCVSelect);
    ResetVec(BlockHasFlagOp);
    ResetVec(BlockHasShiftOp);
    ResetVec(BlockHasLoadContext);
    ResetVec(BlockPredCount);
    ResetVec(TempGPRLiveOut);
    ResetVec(SelfReturnCallRelocs);
    ResetVec(TailProbeRelocs);
    ResetVec(GuestEntries);
    ResetVec(EntryPointTargets);
    ResetVec(ExtraCodePages);
    ResetVec(ColdRetRelocs);
    ResetVec(FusedNZCVSelects);
    ResetVec(LiveAfterGpr);
    ResetVec(ElideExtLoad);
    ResetVec(BlockDirtyRegisters);
    if (BlockReturnTargets.capacity() > kVecCapLimit) {
      fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>>().swap(BlockReturnTargets);
    } else {
      for (auto& V : BlockReturnTargets) {
        ResetVec(V);
      }
      BlockReturnTargets.clear();
    }
    ResetVec(InternalExitTarget);
    ResetVec(ReachDirtyRegisters);
    ResetVec(BlockInLoop);
    ResetVec(MaxPathFrom);
    ResetVec(FlagsLiveIn);
    ResetVec(FlagsLiveInIgnoringReturnExit);
    ResetVec(NonZeroDispatchTargets);
    ResetVec(AllDispatchTargets);
#if defined(WAFEX_SNAPSHOT_COMPILER)
    ResetVec(XSaveEntryProbes);
    ResetVec(SplitStoreProbes);
    ResetVec(SplitStoreGroups);
    ResetVec(MaskedStorePairs);
    ResetVec(MaskedStorePairedHighs);
    ResetVec(MaskedLoadPairs);
    ResetVec(StoreInterveningDefs);
#endif
  }
};

class FastBlockMap {
public:
  explicit FastBlockMap(CompileScratch& Scratch) : S(Scratch) {
    if (S.DenseBlockMap.size() < CompileScratch::kDenseLimit) {
      S.DenseBlockMap.assign(CompileScratch::kDenseLimit, CompileScratch::kInvalidBlock);
    }
    Clear();
  }
  ~FastBlockMap() {
    Clear();
  }
  FastBlockMap(const FastBlockMap&) = delete;
  FastBlockMap& operator=(const FastBlockMap&) = delete;

  void Clear() {
    for (const uint32_t Id : S.PopulatedBlockIDs) {
      S.DenseBlockMap[Id] = CompileScratch::kInvalidBlock;
    }
    S.PopulatedBlockIDs.clear();
    S.SparseBlockMap.clear();
  }

  bool Emplace(uint32_t NodeID, uint32_t BlockIdx) {
    if (NodeID < CompileScratch::kDenseLimit) {
      if (S.DenseBlockMap[NodeID] != CompileScratch::kInvalidBlock) {
        return false;
      }
      S.DenseBlockMap[NodeID] = BlockIdx;
      S.PopulatedBlockIDs.push_back(NodeID);
      return true;
    }
    return S.SparseBlockMap.emplace(NodeID, BlockIdx).second;
  }

  [[nodiscard]] int32_t Find(uint32_t NodeID) const {
    if (NodeID < CompileScratch::kDenseLimit) {
      const uint32_t V = S.DenseBlockMap[NodeID];
      return V == CompileScratch::kInvalidBlock ? -1 : static_cast<int32_t>(V);
    }
    const auto It = S.SparseBlockMap.find(NodeID);
    return It == S.SparseBlockMap.end() ? -1 : static_cast<int32_t>(It->second);
  }

private:
  CompileScratch& S;
};

thread_local const FastBlockMap* ActiveFastBlockMap = nullptr;
struct ActiveFastBlockMapGuard {
  const FastBlockMap* Prev;
  explicit ActiveFastBlockMapGuard(const FastBlockMap* Map) : Prev(ActiveFastBlockMap) {
    ActiveFastBlockMap = Map;
  }
  ~ActiveFastBlockMapGuard() {
    ActiveFastBlockMap = Prev;
  }
};
uint64_t SpillLocalKey(uint32_t Slot, IR::RegClass Class) {
  return (static_cast<uint64_t>(Class) << 32) | Slot;
}

uint32_t LocalForRegister(IR::PhysicalRegister Register) {
  if (Register.AsRegClass() == IR::RegClass::GPR) {
    Require(Register.Reg < WasmGPRLocalCount, "Wasm64 GPR register is out of range: {}", Register.Reg);
    return WasmGPRLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::GPRFixed) {
    Require(Register.Reg < GuestFixedRegisterCount, "Wasm64 fixed GPR register is out of range: {}", Register.Reg);
    return WasmFixedRegisterLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 vector register is out of range: {}", Register.Reg);
    return WasmFPRLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 fixed vector register is out of range: {}", Register.Reg);
    return WasmFixedFPRLocalBase + Register.Reg;
  }
  Require(false, "Wasm64 register class has no local mapping");
  return 0;
}

uint32_t HighLocalForRegister(IR::PhysicalRegister Register) {
  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 high vector register is out of range: {}", Register.Reg);
    return WasmFPRHighLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 high fixed vector register is out of range: {}", Register.Reg);
    return WasmFixedFPRHighLocalBase + Register.Reg;
  }
  Require(false, "Wasm64 high local mapping only supports FPR registers");
  return 0;
}

void EmitValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
  Require(!Value.IsInvalid(), "Wasm64 JIT received an invalid SSA operand");

  if (!Value.IsImmediate()) {
    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    if (Header->Op == IR::IROps::OP_INLINECONSTANT) {
      const auto* Constant = IR.GetOp<IR::IROp_InlineConstant>(Value);
      const int64_t Imm = Header->Size == IR::OpSize::i32Bit
        ? static_cast<int64_t>(static_cast<uint32_t>(Constant->Constant))
        : Constant->Constant;
      Function.I64Const(Imm);
      return;
    }
    if (Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      const auto* Offset = IR.GetOp<IR::IROp_InlineEntrypointOffset>(Value);
      uint64_t Target = GuestEntry + static_cast<uint64_t>(Offset->Offset);
      if (Header->Size == IR::OpSize::i32Bit) {
        Target &= 0xffff'ffffULL;
      } else {
        Require(Header->Size == IR::OpSize::i64Bit, "Wasm64 only lowers 64-bit entrypoint offsets");
      }
      Function.I64Const(std::bit_cast<int64_t>(Target));
      return;
    }
  }

  const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  if (!Value.IsImmediate() && Register.AsRegClass() == IR::RegClass::Invalid) {
    Require(false, "Wasm64 EmitValue unallocated op {} id {}", IR::GetName(IR.GetOp<IR::IROp_Header>(Value)->Op), Value.ID());
  }
  Function.LocalGet(LocalForRegister(Register));
}

void EmitUnsupported(const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 JIT received null IR opcode");
  Require(false, "Wasm64 JIT does not implement IR opcode {}", IR::GetName(IROp->Op));
}

bool LoweringContext::TryResolveConstantValue(IR::OrderedNodeWrapper Value, uint64_t& Out) const {
  if (TryGetRIPConstant(IR, Value, GuestEntry, Out)) {
    return true;
  }
  if (Value.IsInvalid()) {
    return false;
  }
  const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount && KnownGPRConstants[Reg.Reg].has_value()) {
    Out = *KnownGPRConstants[Reg.Reg];
    return true;
  }
  if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount &&
      KnownFixedGPRConstants[Reg.Reg].has_value()) {
    Out = *KnownFixedGPRConstants[Reg.Reg];
    return true;
  }
  return false;
}

void LoweringContext::SetKnownGPRConstant(IR::PhysicalRegister Reg, std::optional<uint64_t> Value) {
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    KnownGPRConstants[Reg.Reg] = Value;
    KnownReadOnlyBasePage[Reg.Reg].reset();
    if (Value && *Value <= 0xffffffffULL) {
      KnownZeroExt32GPRMask |= (1u << Reg.Reg);
    } else {
      KnownZeroExt32GPRMask &= ~(1u << Reg.Reg);
    }
  } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    KnownFixedGPRConstants[Reg.Reg] = Value;
    KnownFixedReadOnlyBasePage[Reg.Reg].reset();
    if (Value && *Value <= 0xffffffffULL) {
      KnownFixedZeroExt32GPRMask |= (1u << Reg.Reg);
    } else {
      KnownFixedZeroExt32GPRMask &= ~(1u << Reg.Reg);
    }
  }
}

void LoweringContext::ClearKnownGPRConstants() {
  KnownGPRConstants.fill(std::nullopt);
  KnownFixedGPRConstants.fill(std::nullopt);
  KnownZeroExt32GPRMask = 0;
  KnownFixedZeroExt32GPRMask = 0;
  ClearKnownReadOnlyBasePages();
  // H2-w387: Invalidate proven same-page read/write spans on any BB/call/clobber barrier.
  ClearProvenPageSpans();
  ActiveCoalescedSpan.Clear();
}

bool LoweringContext::IsKnownZeroExt32Wrapper(IR::OrderedNodeWrapper Value) const {
  if (Value.IsInvalid()) {
    return false;
  }
  uint64_t ConstVal = 0;
  if (TryResolveConstantValue(Value, ConstVal)) {
    return ConstVal <= 0xffffffffULL;
  }
  const IR::PhysicalRegister Reg = Value.IsImmediate()
    ? IR::PhysicalRegister(Value)
    : IR::PhysicalRegister(IR.GetNode(Value));
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    return (KnownZeroExt32GPRMask & (1u << Reg.Reg)) != 0u;
  }
  if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    return (KnownFixedZeroExt32GPRMask & (1u << Reg.Reg)) != 0u;
  }
  return false;
}

void LoweringContext::SetKnownZeroExt32GPR(IR::PhysicalRegister Reg, bool IsZExt32) {
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    if (IsZExt32) {
      KnownZeroExt32GPRMask |= (1u << Reg.Reg);
    } else {
      KnownZeroExt32GPRMask &= ~(1u << Reg.Reg);
    }
  } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    if (IsZExt32) {
      KnownFixedZeroExt32GPRMask |= (1u << Reg.Reg);
    } else {
      KnownFixedZeroExt32GPRMask &= ~(1u << Reg.Reg);
    }
  }
}

std::optional<uint64_t> LoweringContext::TryResolveReadOnlyBasePage(IR::OrderedNodeWrapper Value) const {
  uint64_t Val = 0;
  if (TryResolveConstantValue(Value, Val)) {
    if (Val >= 0x10000ULL) {
      return Val & ~uint64_t {WasmMemoryPageMask};
    }
    return std::nullopt;
  }
  if (Value.IsInvalid()) {
    return std::nullopt;
  }
  const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    return KnownReadOnlyBasePage[Reg.Reg];
  }
  if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    return KnownFixedReadOnlyBasePage[Reg.Reg];
  }
  return std::nullopt;
}

void LoweringContext::SetKnownReadOnlyBasePage(IR::PhysicalRegister Reg, std::optional<uint64_t> Page) {
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    KnownReadOnlyBasePage[Reg.Reg] = Page;
  } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    KnownFixedReadOnlyBasePage[Reg.Reg] = Page;
  }
}

void LoweringContext::ClearKnownReadOnlyBasePages() {
  KnownReadOnlyBasePage.fill(std::nullopt);
  KnownFixedReadOnlyBasePage.fill(std::nullopt);
}

bool TryEmitSharedColdExit(LoweringContext& Context, WasmExitReason Reason) {
  if (Context.SharedColdExitDepth == 0) {
    return false;
  }
  auto& Function = Context.Function;
  const auto Depth = Function.CurrentControlDepth();
  Require(Depth >= Context.SharedColdExitDepth, "Wasm64 shared exit block is not open");
  if (Context.ActiveDeferredReturnFlags.has_value()) {
    Context.EmitDeferredReturnFlagsReplay();
  }
  Function.I64Const(static_cast<int64_t>(Reason));
  Require(Function.Br(Depth - Context.SharedColdExitDepth), "Wasm64 could not branch to shared cold exit");
  return true;
}

void EmitMaterializeGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask) {
  bool EmittedAny = false;
  constexpr uint32_t GPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  uint32_t GprBits = Mask.GPRMask & ((uint32_t {1} << GuestGPRCount) - 1u);
  while (GprBits != 0u) {
    const uint32_t Register = static_cast<uint32_t>(std::countr_zero(GprBits));
    GprBits &= GprBits - 1u;
    const uint32_t Offset = GPRStateOffset + Register * sizeof(uint64_t);
    Require(Function.EmitStoreStateLocal(WasmStateParameter, WasmFixedRegisterLocalBase + Register,
                                         CodeEmitter::Wasm::I64Store, 3, Offset, false),
            "Wasm64 could not store guest GPR {}", Register);
    EmittedAny = true;
  }

  constexpr uint32_t PFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
  constexpr uint32_t AFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
  if (Mask.PF) {
    Require(Function.EmitStoreStateLocal(WasmStateParameter, WasmFixedRegisterLocalBase + GuestPFRegister,
                                         CodeEmitter::Wasm::I64Store32, 2, PFOffset, false),
            "Wasm64 could not store guest PF state");
    EmittedAny = true;
  }
  if (Mask.AF) {
    Require(Function.EmitStoreStateLocal(WasmStateParameter, WasmFixedRegisterLocalBase + GuestAFRegister,
                                         CodeEmitter::Wasm::I64Store32, 2, AFOffset, false),
            "Wasm64 could not store guest AF state");
    EmittedAny = true;
  }
  if (Mask.NZCV) {
    constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    Require(Function.EmitStoreStateLocal(WasmStateParameter, WasmNZCVLocal,
                                         CodeEmitter::Wasm::I32Store, 2, NZCVOffset, false),
            "Wasm64 could not store guest NZCV state");
    EmittedAny = true;
  }
  if (EmittedAny) {
    Function.FlushPeepholeTrackers();
  }
  EmitMaterializeVectorRegisters(Function, WasmStateParameter, WasmFixedFPRLocalBase, Mask.XMMMask);
  bool EmittedExt = false;
  if (Mask.ExtGPRMask != 0) {
    static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
    constexpr uint32_t ExtGPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtGPR[0]);
    uint32_t ExtGprBits = Mask.ExtGPRMask & ((uint32_t {1} << GuestExtGPRCount) - 1u);
    while (ExtGprBits != 0u) {
      const uint32_t Register = static_cast<uint32_t>(std::countr_zero(ExtGprBits));
      ExtGprBits &= ExtGprBits - 1u;
      const uint32_t Offset = ExtGPRStateOffset + Register * sizeof(uint64_t);
      Require(Function.EmitStoreStateLocal(WasmStateParameter, WasmExtGPRLocalBase + Register,
                                           CodeEmitter::Wasm::I64Store, 3, Offset, false),
              "Wasm64 could not store guest ExtGPR {}", Register);
      EmittedExt = true;
    }
  }
  if (EmittedExt) {
    Function.FlushPeepholeTrackers();
  }
  if (Mask.ExtVecMask != 0) {
    constexpr uint32_t ExtVecStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtVec[0][0]);
    uint32_t ExtVecBits = Mask.ExtVecMask & ((uint32_t {1} << GuestExtVecCount) - 1u);
    while (ExtVecBits != 0u) {
      const uint32_t Register = static_cast<uint32_t>(std::countr_zero(ExtVecBits));
      ExtVecBits &= ExtVecBits - 1u;
      const uint32_t Offset = ExtVecStateOffset + Register * 16u;
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmExtVecLocalBase + Register);
      Require(Function.V128Store(Offset, 4), "Wasm64 could not store guest ExtVec {}", Register);
    }
  }
}

void EmitRestoreGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask) {
  bool EmittedAny = false;
  constexpr uint32_t GPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  uint32_t GprBits = Mask.GPRMask & ((uint32_t {1} << GuestGPRCount) - 1u);
  while (GprBits != 0u) {
    const uint32_t Register = static_cast<uint32_t>(std::countr_zero(GprBits));
    GprBits &= GprBits - 1u;
    const uint32_t Offset = GPRStateOffset + Register * sizeof(uint64_t);
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load, 3, Offset,
                                           WasmFixedRegisterLocalBase + Register, false, false),
            "Wasm64 could not load guest GPR {}", Register);
    EmittedAny = true;
  }
  if (Mask.PF) {
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load32U, 2,
                                           offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw),
                                           WasmFixedRegisterLocalBase + GuestPFRegister, true, false),
            "Wasm64 could not load guest PF state");
    EmittedAny = true;
  }
  if (Mask.AF) {
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load32U, 2,
                                           offsetof(FEXCore::Core::CpuStateFrame, State.af_raw),
                                           WasmFixedRegisterLocalBase + GuestAFRegister, true, false),
            "Wasm64 could not load guest AF state");
    EmittedAny = true;
  }
  if (Mask.NZCV) {
    constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I32Load, 2,
                                           NZCVOffset, WasmNZCVLocal, false, false),
            "Wasm64 could not load guest NZCV state");
    EmittedAny = true;
  }
  if (EmittedAny) {
    Function.FlushPeepholeTrackers();
  }
  EmitRestoreVectorRegisters(Function, WasmStateParameter, WasmFixedFPRLocalBase, Mask.XMMMask);
  bool EmittedExt = false;
  if (Mask.ExtGPRMask != 0) {
    constexpr uint32_t ExtGPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtGPR[0]);
    uint32_t ExtGprBits = Mask.ExtGPRMask & ((uint32_t {1} << GuestExtGPRCount) - 1u);
    while (ExtGprBits != 0u) {
      const uint32_t Register = static_cast<uint32_t>(std::countr_zero(ExtGprBits));
      ExtGprBits &= ExtGprBits - 1u;
      const uint32_t Offset = ExtGPRStateOffset + Register * sizeof(uint64_t);
      Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load, 3, Offset,
                                             WasmExtGPRLocalBase + Register, false, false),
              "Wasm64 could not load guest ExtGPR {}", Register);
      EmittedExt = true;
    }
  }
  if (EmittedExt) {
    Function.FlushPeepholeTrackers();
  }
  if (Mask.ExtVecMask != 0) {
    constexpr uint32_t ExtVecStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtVec[0][0]);
    uint32_t ExtVecBits = Mask.ExtVecMask & ((uint32_t {1} << GuestExtVecCount) - 1u);
    while (ExtVecBits != 0u) {
      const uint32_t Register = static_cast<uint32_t>(std::countr_zero(ExtVecBits));
      ExtVecBits &= ExtVecBits - 1u;
      Function.LocalGet(WasmStateParameter);
      const uint32_t Offset = ExtVecStateOffset + Register * 16u;
      Require(Function.V128Load(Offset, 4), "Wasm64 could not load guest ExtVec {}", Register);
      Function.LocalSet(WasmExtVecLocalBase + Register);
    }
  }
}

uint32_t LoweringContext::GetBlockIndex(IR::OrderedNodeWrapper Target, const char* BranchKind) const {
  Require(Target.IsPointer(), "Wasm64 {} target is not a block node", BranchKind);
  if (ActiveFastBlockMap != nullptr) {
    const int32_t Idx = ActiveFastBlockMap->Find(Target.ID().Value);
    Require(Idx >= 0, "Wasm64 {} target node {} is outside the compiled IR", BranchKind, Target.ID().Value);
    return static_cast<uint32_t>(Idx);
  }
  const auto It = BlockIndexByNode.find(Target.ID().Value);
  Require(It != BlockIndexByNode.end(), "Wasm64 {} target node {} is outside the compiled IR", BranchKind, Target.ID().Value);
  return It->second;
}

namespace {
uint32_t FastMemWidth(WasmFastMemKind Kind) {
  switch (Kind) {
  case WasmFastMemKind::Load8:
  case WasmFastMemKind::Store8: return 1;
  case WasmFastMemKind::Load16:
  case WasmFastMemKind::Store16: return 2;
  case WasmFastMemKind::Load32:
  case WasmFastMemKind::Store32: return 4;
  case WasmFastMemKind::Load64:
  case WasmFastMemKind::Store64: return 8;
  case WasmFastMemKind::Load128:
  case WasmFastMemKind::Store128: return 16;
  default: Require(false, "Wasm64 unsupported FastMem helper kind {}", static_cast<uint8_t>(Kind)); return 0;
  }
}

bool FastMemIsLoad(WasmFastMemKind Kind) {
  return static_cast<uint8_t>(Kind) <= static_cast<uint8_t>(WasmFastMemKind::Load128);
}

bool IsFastX87Kind(WasmFastMemKind Kind) {
  return static_cast<uint8_t>(Kind) >= static_cast<uint8_t>(WasmFastMemKind::F80FromF32) &&
         static_cast<uint8_t>(Kind) <= static_cast<uint8_t>(WasmFastMemKind::X87BinaryStack);
}

WasmCompiledInternalHelper BuildFastX87Helper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool UseMem32Table32 = false) {
  auto ApplyAddressMode = [UseMem32Table32](CodeEmitter::FunctionEmitter& Fn) {
    if (UseMem32Table32) {
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I32});
    }
  };
  constexpr std::array<uint8_t, 16> Zero16 {};
  constexpr uint32_t FCWOffset = offsetof(FEXCore::Core::CpuStateFrame, State.FCW);
  constexpr uint32_t PEFlagOffset =
    offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_PE_LOC;

  auto BranchIfMiss = [](CodeEmitter::FunctionEmitter& Fn, uint32_t Depth, const char* Msg) {
    Require(Fn.BrIfUnlikely(Depth), Msg);
  };

  auto EmitPackExt80Return = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t SigLocal, uint32_t SeLocal) {
    Fn.V128Const(Zero16);
    Fn.LocalGet(SigLocal);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 x87 fast helper could not pack significand");
    Fn.LocalGet(SeLocal);
    Require(Fn.I64x2ReplaceLane(1), "Wasm64 x87 fast helper could not pack sign/exponent");
    Fn.Return();
  };

  auto EmitPackScalar64Return = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t BitsLocal) {
    Fn.V128Const(Zero16);
    Fn.LocalGet(BitsLocal);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 x87 fast helper could not pack scalar bits");
    Fn.Return();
  };

  if (Kind == WasmFastMemKind::X87BinaryStack) {
    // Bit-exact inline Wasm fast path for x87 register-stack FADD/FSUB/FMUL/FDIV
    // when FCW has PC=53, RN, and all 6 exceptions masked ((FCW & 0x0F3F) == 0x023F).
    // Preserves result bits, sticky PE, C1 round-up, FTW, and TOP bit-for-bit.
    // (param 0: i64 frame, param 1: i64 packed) -> ()
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}, {}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::I32},
      UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                      : CodeEmitter::FunctionEmitter::LocalLayout::Declared};
    constexpr uint32_t Frame = 0, Packed = 1;
    constexpr uint32_t Top = 2, Ftw = 3, OpKind = 4, Src1 = 5, Src2 = 6, Dst = 7, Inexact = 8, RoundedUp = 9;
    constexpr uint32_t Sig = 10, Se = 11, Exp = 12, PtrOrBits = 13;
    constexpr uint32_t Fa = 14, Fb = 15, Fr = 16, Fv = 17, Ferr = 18, Fah = 19, Fal = 20, Fbh = 21, Fbl = 22;
    ApplyAddressMode(Fn);
    constexpr uint32_t Pop = 23;

    constexpr uint32_t TopOffset =
      offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_TOP_LOC;
    constexpr uint32_t C1Offset =
      offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_C1_LOC;
    constexpr uint32_t FtwOffset = offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW);
    constexpr uint32_t MmOffset = offsetof(FEXCore::Core::CpuStateFrame, State.mm);

    Require(Fn.Block(), "Wasm64 X87BinaryStack miss block");

    // Require RN (RC=0), PC=53 (PC=2), all 6 exceptions masked (0x3F).
    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 X87BinaryStack load FCW");
    Fn.I32Const(0x0F3F);
    Fn.I32And();
    Fn.I32Const(0x023F);
    Fn.I32Ne();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack FCW fallback");

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(TopOffset), "Wasm64 X87BinaryStack load TOP");
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Top);

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(FtwOffset), "Wasm64 X87BinaryStack load FTW");
    Fn.LocalSet(Ftw);

    Fn.LocalGet(Packed);
    Fn.I32WrapI64();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(OpKind);

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(16);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Src1);

    Fn.LocalGet(Ftw);
    Fn.LocalGet(Src1);
    Fn.I32ShrU();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack empty src1 fallback");

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(24);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Src2);

    Fn.LocalGet(Ftw);
    Fn.LocalGet(Src2);
    Fn.I32ShrU();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack empty src2 fallback");

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(8);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Dst);

    // Helper: load mm[Slot] as exact IEEE-754 f64 in [2^-400, 2^400] or +/-0.0.
    auto EmitLoadSlotF64 = [&](uint32_t SlotLocal, uint32_t OutF64Local, bool RejectZero) {
      Fn.LocalGet(Frame);
      Fn.LocalGet(SlotLocal);
      Fn.I64ExtendI32U();
      Fn.I64Const(4);
      Fn.I64Shl();
      Fn.I64Add();
      Fn.LocalTee(PtrOrBits);
      Require(Fn.I64Load(MmOffset), "Wasm64 X87BinaryStack load mm sig");
      Fn.LocalSet(Sig);

      Fn.LocalGet(PtrOrBits);
      Require(Fn.I64Load16U(MmOffset + 8), "Wasm64 X87BinaryStack load mm se");
      Fn.LocalTee(Se);
      Fn.I64Const(0x7FFF);
      Fn.I64And();
      Fn.LocalTee(Exp);
      Fn.I64Eqz();
      Fn.If();
        if (RejectZero) {
          BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack zero divisor fallback");
        } else {
          Fn.LocalGet(Sig);
          Fn.I64Eqz();
          Fn.I32Eqz();
          BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack denormal fallback");
          Fn.LocalGet(Se);
          Fn.I64Const(15);
          Fn.I64ShrU();
          Fn.I64Const(63);
          Fn.I64Shl();
          Fn.F64ReinterpretI64();
          Fn.LocalSet(OutF64Local);
        }
      Fn.Else();
        // Normal range [15983, 16783] and exact 53-bit significand (integer bit 1, low 11 bits 0).
        Fn.LocalGet(Exp);
        Fn.I64Const(15983);
        Fn.I64LtU();
        Fn.LocalGet(Exp);
        Fn.I64Const(16783);
        Fn.I64GtU();
        Fn.I32Or();
        Fn.LocalGet(Sig);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.I32Or();
        BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack precision/range fallback");

        Fn.LocalGet(Se);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalGet(Exp);
        Fn.I64Const(15360);
        Fn.I64Sub();
        Fn.I64Const(52);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(Sig);
        Fn.I64Const(11);
        Fn.I64ShrU();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Or();
        Fn.F64ReinterpretI64();
        Fn.LocalSet(OutF64Local);
      Fn.End();
    };

    auto EmitDekkerSplit = [&](uint32_t X, uint32_t Hi, uint32_t Lo) {
      // c = 134217729.0 * x; hi = c - (c - x); lo = x - hi;
      Fn.F64Const(134217729.0);
      Fn.LocalGet(X);
      Fn.F64Mul();
      Fn.LocalTee(Fv);
      Fn.LocalGet(Fv);
      Fn.LocalGet(X);
      Fn.F64Sub();
      Fn.F64Sub();
      Fn.LocalTee(Hi);
      Fn.Drop();
      Fn.LocalGet(X);
      Fn.LocalGet(Hi);
      Fn.F64Sub();
      Fn.LocalSet(Lo);
    };

    EmitLoadSlotF64(Src1, Fa, false);
    EmitLoadSlotF64(Src2, Fb, false);
    // For div (OpKind == 3), zero divisor falls back to SoftFloat.
    Fn.LocalGet(OpKind);
    Fn.I32Const(3);
    Fn.I32Eq();
    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.I32And();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack zero divisor fallback");

    // Compute Fr, Inexact, RoundedUp per OpKind (0=Add, 1=Sub, 2=Mul, 3=Div).
    Fn.LocalGet(OpKind);
    Fn.I32Const(1);
    Fn.I32LeU();
    Fn.If();
      // Add (0) or Sub (1): negate Fb for Sub, then exact TwoSum.
      Fn.LocalGet(OpKind);
      Fn.If();
        Fn.LocalGet(Fb);
        Fn.I64ReinterpretF64();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Xor();
        Fn.F64ReinterpretI64();
        Fn.LocalSet(Fb);
      Fn.End();

      Fn.LocalGet(Fa);
      Fn.LocalGet(Fb);
      Fn.F64Add();
      Fn.LocalTee(Fr);
      Fn.LocalGet(Fa);
      Fn.F64Sub();
      Fn.LocalSet(Fv);
      // err = (Fa - (Fr - Fv)) + (Fb - Fv)
      Fn.LocalGet(Fa);
      Fn.LocalGet(Fr);
      Fn.LocalGet(Fv);
      Fn.F64Sub();
      Fn.F64Sub();
      Fn.LocalGet(Fb);
      Fn.LocalGet(Fv);
      Fn.F64Sub();
      Fn.F64Add();
      Fn.LocalTee(Ferr);
      Fn.F64Const(0.0);
      Fn.F64Ne();
      Fn.LocalTee(Inexact);
      Fn.If();
        // RoundedUp = (Fr > 0.0) ? (Ferr < 0.0) : (Ferr > 0.0)
        Fn.LocalGet(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Lt();
        Fn.LocalGet(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Gt();
        Fn.LocalGet(Fr);
        Fn.F64Const(0.0);
        Fn.F64Gt();
        Fn.Select();
        Fn.LocalSet(RoundedUp);
      Fn.Else();
        Fn.I32Const(0);
        Fn.LocalSet(RoundedUp);
      Fn.End();
    Fn.Else();
      Fn.LocalGet(OpKind);
      Fn.I32Const(2);
      Fn.I32Eq();
      Fn.If();
        // Mul (2): Fr = Fa * Fb; Dekker exact product error.
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fb);
        Fn.F64Mul();
        Fn.LocalSet(Fr);
        EmitDekkerSplit(Fa, Fah, Fal);
        EmitDekkerSplit(Fb, Fbh, Fbl);
        // err = (((Fah*Fbh - Fr) + Fah*Fbl) + Fal*Fbh) + Fal*Fbl
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.LocalGet(Fr);
        Fn.F64Sub();
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalTee(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Ne();
        Fn.LocalTee(Inexact);
        Fn.If();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Lt();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.LocalGet(Fr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.Select();
          Fn.LocalSet(RoundedUp);
        Fn.Else();
          Fn.I32Const(0);
          Fn.LocalSet(RoundedUp);
        Fn.End();
      Fn.Else();
        Fn.LocalGet(OpKind);
        Fn.I32Const(3);
        Fn.I32Ne();
        BranchIfMiss(Fn, 2, "Wasm64 X87BinaryStack unknown op fallback");
        // Div (3): Fr = Fa / Fb; rem = (Fa - Fr*Fb) - dekker_err(Fr, Fb).
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fb);
        Fn.F64Div();
        Fn.LocalTee(Fr);
        // Guard |Fr| within safe Dekker split exponent range [0x036, 0x7CA].
        Fn.I64ReinterpretF64();
        Fn.I64Const(52);
        Fn.I64ShrU();
        Fn.I64Const(0x7FF);
        Fn.I64And();
        Fn.LocalTee(Exp);
        Fn.I64Eqz();
        Fn.I32Eqz();
        Fn.If();
          Fn.LocalGet(Exp);
          Fn.I64Const(0x036);
          Fn.I64LtU();
          Fn.LocalGet(Exp);
          Fn.I64Const(0x7CA);
          Fn.I64GtU();
          Fn.I32Or();
          BranchIfMiss(Fn, 3, "Wasm64 X87BinaryStack div range fallback");
        Fn.End();

        EmitDekkerSplit(Fr, Fah, Fal);
        EmitDekkerSplit(Fb, Fbh, Fbl);
        // p = Fr * Fb (in Fv); perr = (((Fah*Fbh - p) + Fah*Fbl) + Fal*Fbh) + Fal*Fbl
        Fn.LocalGet(Fr);
        Fn.LocalGet(Fb);
        Fn.F64Mul();
        Fn.LocalSet(Fv);
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.LocalGet(Fv);
        Fn.F64Sub();
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalSet(Ferr);
        // diff = (Fa - p) - perr
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fv);
        Fn.F64Sub();
        Fn.LocalGet(Ferr);
        Fn.F64Sub();
        Fn.LocalTee(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Ne();
        Fn.LocalTee(Inexact);
        Fn.If();
          // RoundedUp = (Fa > 0.0) ? (diff < 0.0) : (diff > 0.0)
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Lt();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.LocalGet(Fa);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.Select();
          Fn.LocalSet(RoundedUp);
        Fn.Else();
          Fn.I32Const(0);
          Fn.LocalSet(RoundedUp);
        Fn.End();
      Fn.End();
    Fn.End();

    // Convert Fr to Ext80 and validate finite non-subnormal.
    Fn.LocalGet(Fr);
    Fn.I64ReinterpretF64();
    Fn.LocalTee(PtrOrBits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack inf/nan result fallback");

    Fn.LocalGet(PtrOrBits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(Sig);

    Fn.LocalGet(PtrOrBits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalSet(Se);

    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack subnormal result fallback");
      // Exact +/-0.0: Sig=0, Se=(Sign<<15).
    Fn.Else();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
      Fn.LocalGet(Sig);
      Fn.I64Const(11);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalSet(Sig);

      Fn.LocalGet(Se);
      Fn.LocalGet(Exp);
      Fn.I64Const(15360);
      Fn.I64Add();
      Fn.I64Or();
      Fn.LocalSet(Se);
    Fn.End();

    // Write mm[Dst] = {Sig, Se}.
    Fn.LocalGet(Frame);
    Fn.LocalGet(Dst);
    Fn.I64ExtendI32U();
    Fn.I64Const(4);
    Fn.I64Shl();
    Fn.I64Add();
    Fn.LocalTee(PtrOrBits);
    Fn.LocalGet(Sig);
    Require(Fn.I64Store(MmOffset), "Wasm64 X87BinaryStack store mm sig");
    Fn.LocalGet(PtrOrBits);
    Fn.LocalGet(Se);
    Require(Fn.I64Store(MmOffset + 8), "Wasm64 X87BinaryStack store mm se");

    // Update C1 and sticky PE.
    Fn.LocalGet(Frame);
    Fn.LocalGet(RoundedUp);
    Require(Fn.I32Store8(C1Offset), "Wasm64 X87BinaryStack store C1");

    Fn.LocalGet(Inexact);
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.I32Const(1);
      Require(Fn.I32Store8(PEFlagOffset), "Wasm64 X87BinaryStack store PE");
    Fn.End();

    // WriteSlotExt80 marks the destination occupied before the optional pop.
    Fn.LocalGet(Ftw);
    Fn.I32Const(1);
    Fn.LocalGet(Dst);
    Fn.I32Shl();
    Fn.I32Or();
    Fn.LocalSet(Ftw);

    Fn.LocalGet(Packed);
    Fn.I64Const(32);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(Pop);

    Fn.LocalGet(Pop);
    Fn.If();
      Fn.LocalGet(Ftw);
      Fn.I32Const(1);
      Fn.LocalGet(Top);
      Fn.I32Shl();
      Fn.I32Const(-1);
      Fn.I32Xor();
      Fn.I32And();
      Fn.LocalSet(Ftw);
    Fn.End();

    Fn.LocalGet(Frame);
    Fn.LocalGet(Ftw);
    Require(Fn.I32Store8(FtwOffset), "Wasm64 X87BinaryStack store FTW");

    Fn.LocalGet(Pop);
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.LocalGet(Top);
      Fn.I32Const(1);
      Fn.I32Add();
      Fn.I32Const(7);
      Fn.I32And();
      Require(Fn.I32Store8(TopOffset), "Wasm64 X87BinaryStack store popped TOP");
    Fn.End();
    Fn.Return();

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(WasmSoftFloatUnaryOperation::BinaryStack));
    Fn.V128Const(Zero16);
    Fn.LocalGet(Packed);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 X87BinaryStack miss pack");
    Fn.Call(FallbackLocalImport);
    Fn.Drop();
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80FromF32) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Bits = 3, Exp = 4, Mant = 5;
    constexpr uint32_t Sig = 6, Se = 7;

    Require(Fn.Block(), "Wasm64 F80FromF32 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I32x4ExtractLane(0), "Wasm64 F80FromF32 extract lane 0");
    Fn.LocalTee(Bits);
    Fn.I32Const(23);
    Fn.I32ShrU();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(Exp);

    Fn.LocalGet(Bits);
    Fn.I32Const(0x7FFFFF);
    Fn.I32And();
    Fn.LocalSet(Mant);

    Fn.LocalGet(Exp);
    Fn.I32Eqz();
    Fn.If();
      Fn.LocalGet(Mant);
      Fn.I32Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80FromF32 denormal fallback");
      Fn.I64Const(0);
      Fn.LocalSet(Sig);
      Fn.LocalGet(Bits);
      Fn.I32Const(31);
      Fn.I32ShrU();
      Fn.I32Const(15);
      Fn.I32Shl();
      Fn.I64ExtendI32U();
      Fn.LocalSet(Se);
      EmitPackExt80Return(Fn, Sig, Se);
    Fn.End();

    Fn.LocalGet(Exp);
    Fn.I32Const(0xFF);
    Fn.I32Eq();
    BranchIfMiss(Fn, 0, "Wasm64 F80FromF32 inf/nan fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(Mant);
    Fn.I64ExtendI32U();
    Fn.I64Const(40);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(Sig);

    Fn.LocalGet(Bits);
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.I32Const(15);
    Fn.I32Shl();
    Fn.LocalGet(Exp);
    Fn.I32Const(16256);
    Fn.I32Add();
    Fn.I32Or();
    Fn.I64ExtendI32U();
    Fn.LocalSet(Se);
    EmitPackExt80Return(Fn, Sig, Se);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80FromF64) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Bits = 3, Exp = 4, Mant = 5, Sig = 6, Se = 7;

    Require(Fn.Block(), "Wasm64 F80FromF64 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80FromF64 extract lane 0");
    Fn.LocalTee(Bits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(Exp);

    Fn.LocalGet(Bits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(Mant);

    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Mant);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80FromF64 denormal fallback");
      Fn.I64Const(0);
      Fn.LocalSet(Sig);
      Fn.LocalGet(Bits);
      Fn.I64Const(63);
      Fn.I64ShrU();
      Fn.I64Const(15);
      Fn.I64Shl();
      Fn.LocalSet(Se);
      EmitPackExt80Return(Fn, Sig, Se);
    Fn.End();

    Fn.LocalGet(Exp);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 0, "Wasm64 F80FromF64 inf/nan fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(Mant);
    Fn.I64Const(11);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(Sig);

    Fn.LocalGet(Bits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(Se);
    EmitPackExt80Return(Fn, Sig, Se);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80ToF64) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    ApplyAddressMode(Fn);
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Sig = 3, Se = 4, Exp = 5, Bits = 6;

    Require(Fn.Block(), "Wasm64 F80ToF64 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80ToF64 extract sig");
    Fn.LocalSet(Sig);
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80ToF64 extract se");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(Se);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80ToF64 denormal fallback");
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(63);
      Fn.I64Shl();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Exact 53-bit normal in f64 range: (Sig & 0x80000000000007FF) == 0x8000000000000000 && Exp in [15361, 17406]
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Eq();

    Fn.LocalGet(Exp);
    Fn.I64Const(15361);
    Fn.I64Sub();
    Fn.I64Const(2045);
    Fn.I64LeU();
    Fn.I32And();
    Fn.If();
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(63);
      Fn.I64Shl();
      Fn.LocalGet(Exp);
      Fn.I64Const(15360);
      Fn.I64Sub();
      Fn.I64Const(52);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalGet(Sig);
      Fn.I64Const(11);
      Fn.I64ShrU();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
      Fn.I64And();
      Fn.I64Or();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Inexact 64->53 RNE rounding when PE is already sticky and FCW.RC == 0.
    // Require Exp in [15361, 17405] so rounding carry cannot overflow f64 max.
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64And();
    Fn.I64Eqz();

    Fn.LocalGet(Exp);
    Fn.I64Const(15361);
    Fn.I64Sub();
    Fn.I64Const(2044);
    Fn.I64GtU();
    Fn.I32Or();

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80ToF64 load PE");
    Fn.I32Eqz();
    Fn.I32Or();

    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80ToF64 load FCW");
    Fn.I32Const(0x0C00);
    Fn.I32And();
    Fn.I32Const(0);
    Fn.I32Ne();
    Fn.I32Or();
    BranchIfMiss(Fn, 0, "Wasm64 F80ToF64 slow fallback");

    // Bits = Rem = Sig & 0x7FF; Sig = Sig >> 11 (has implicit bit 52 set).
    Fn.LocalGet(Sig);
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(Bits);
    Fn.LocalGet(Sig);
    Fn.I64Const(11);
    Fn.I64ShrU();
    Fn.LocalSet(Sig);

    // RoundUp = (Rem > 0x400) | ((Rem == 0x400) & (Sig & 1))
    Fn.LocalGet(Sig);
    Fn.LocalGet(Bits);
    Fn.I64Const(0x400);
    Fn.I64GtU();
    Fn.LocalGet(Bits);
    Fn.I64Const(0x400);
    Fn.I64Eq();
    Fn.LocalGet(Sig);
    Fn.I32WrapI64();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32And();
    Fn.I32Or();
    Fn.I64ExtendI32U();
    Fn.I64Add();
    Fn.LocalTee(Sig);

    // If bit 53 is set, shift right by 1 and increment Exp.
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x0020000000000000)));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Const(1);
      Fn.I64ShrU();
      Fn.LocalSet(Sig);
      Fn.LocalGet(Exp);
      Fn.I64Const(1);
      Fn.I64Add();
      Fn.LocalSet(Exp);
    Fn.End();

    Fn.LocalGet(Se);
    Fn.I64Const(15);
    Fn.I64ShrU();
    Fn.I64Const(63);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Sub();
    Fn.I64Const(52);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Or();
    Fn.LocalSet(Bits);
    EmitPackScalar64Return(Fn, Bits);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80ToF32) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    ApplyAddressMode(Fn);
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Sig = 3, Se = 4, Exp = 5, Bits = 6;

    Require(Fn.Block(), "Wasm64 F80ToF32 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80ToF32 extract sig");
    Fn.LocalSet(Sig);
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80ToF32 extract se");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(Se);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80ToF32 denormal fallback");
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(31);
      Fn.I64Shl();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Fast path 1: Exact 24-bit normal in f32 range (zero rounding, works for all FCW).
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x800000FFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Eq();
    Fn.LocalGet(Exp);
    Fn.I64Const(16257);
    Fn.I64Sub();
    Fn.I64Const(253);
    Fn.I64LeU();
    Fn.I32And();
    Fn.If();
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(31);
      Fn.I64Shl();
      Fn.LocalGet(Exp);
      Fn.I64Const(16256);
      Fn.I64Sub();
      Fn.I64Const(23);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalGet(Sig);
      Fn.I64Const(40);
      Fn.I64ShrU();
      Fn.I64Const(0x7FFFFF);
      Fn.I64And();
      Fn.I64Or();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Fast path 2: Exact 53-bit normal rounded to f32 via f32.demote_f64 when RN + masked + sticky PE set.
    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80ToF32 load PE");
    Fn.I32Eqz();
    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80ToF32 load FCW");
    Fn.I32Const(0x0C3F);
    Fn.I32And();
    Fn.I32Const(0x003F);
    Fn.I32Ne();
    Fn.I32Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Ne();
    Fn.I32Or();
    Fn.LocalGet(Exp);
    Fn.I64Const(16257);
    Fn.I64Sub();
    Fn.I64Const(252);
    Fn.I64GtU();
    Fn.I32Or();
    BranchIfMiss(Fn, 0, "Wasm64 F80ToF32 slow fallback");

    Fn.LocalGet(Se);
    Fn.I64Const(15);
    Fn.I64ShrU();
    Fn.I64Const(63);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Sub();
    Fn.I64Const(52);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(11);
    Fn.I64ShrU();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Or();
    Fn.F64ReinterpretI64();
    Fn.F32DemoteF64();
    Fn.I32ReinterpretF32();
    Fn.I64ExtendI32U();
    Fn.LocalSet(Bits);
    EmitPackScalar64Return(Fn, Bits);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80Cmp) {
    // (param 0: i64 frame, param 1: i32 quiet, param 2: v128 lhs, param 3: v128 rhs) -> (result i64)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Quiet = 1, Lhs = 2, Rhs = 3;
    constexpr uint32_t SigA = 4, SeA = 5, ExpA = 6, SigB = 7, SeB = 8, ExpB = 9;
    constexpr int64_t FlagEq = int64_t {1} << IR::FCMP_FLAG_EQ;
    constexpr int64_t FlagLt = int64_t {1} << IR::FCMP_FLAG_LT;

    Require(Fn.Block(), "Wasm64 F80Cmp miss block");
    Fn.LocalGet(Lhs);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Cmp extract SigA");
    Fn.LocalSet(SigA);
    Fn.LocalGet(Lhs);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Cmp extract SeA");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(SeA);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(Rhs);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Cmp extract SigB");
    Fn.LocalSet(SigB);
    Fn.LocalGet(Rhs);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Cmp extract SeB");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(SeB);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalSet(ExpB);

    // Require both operands to be either +-0 (Exp==0 && Sig==0) or normal (1 <= Exp <= 32766 && Sig.bit63==1).
    auto CheckNormalOrZero = [&](uint32_t ExpL, uint32_t SigL) {
      Fn.LocalGet(ExpL);
      Fn.I64Const(0x7FFF);
      Fn.I64Eq();
      BranchIfMiss(Fn, 0, "Wasm64 F80Cmp inf/nan fallback");
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 1, "Wasm64 F80Cmp denormal fallback");
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64And();
        Fn.I64Eqz();
        BranchIfMiss(Fn, 1, "Wasm64 F80Cmp unnormal fallback");
      Fn.End();
    };
    CheckNormalOrZero(ExpA, SigA);
    CheckNormalOrZero(ExpB, SigB);

    // Both zero -> EQ (+0.0 == -0.0)
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Or();
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(FlagEq);
      Fn.Return();
    Fn.End();

    // Canonicalize zero signs to 0: SeA = (ExpA == 0) ? 0 : (SeA >> 15)
    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(0);
      Fn.LocalSet(SeA);
    Fn.Else();
      Fn.LocalGet(SeA);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.LocalSet(SeA);
    Fn.End();

    Fn.LocalGet(ExpB);
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(0);
      Fn.LocalSet(SeB);
    Fn.Else();
      Fn.LocalGet(SeB);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.LocalSet(SeB);
    Fn.End();

    // Different signs: A < B iff A is negative (SeA != 0)
    Fn.LocalGet(SeA);
    Fn.LocalGet(SeB);
    Fn.I64Ne();
    Fn.If();
      Fn.LocalGet(SeA);
      Fn.I64Eqz();
      Fn.If();
        Fn.I64Const(0);
        Fn.Return();
      Fn.Else();
        Fn.I64Const(FlagLt);
        Fn.Return();
      Fn.End();
    Fn.End();

    // Same sign: check exact equality first
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Eq();
    Fn.LocalGet(SigA);
    Fn.LocalGet(SigB);
    Fn.I64Eq();
    Fn.I32And();
    Fn.If();
      Fn.I64Const(FlagEq);
      Fn.Return();
    Fn.End();

    // magLt = (ExpA < ExpB) || (ExpA == ExpB && SigA < SigB)
    // Positive (SeA == 0): A < B iff magLt; Negative (SeA != 0): A < B iff !magLt
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64LtU();
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Eq();
    Fn.LocalGet(SigA);
    Fn.LocalGet(SigB);
    Fn.I64LtU();
    Fn.I32And();
    Fn.I32Or();
    Fn.LocalGet(SeA);
    Fn.I32WrapI64();
    Fn.I32Xor();
    Fn.If();
      Fn.I64Const(FlagLt);
      Fn.Return();
    Fn.End();
    Fn.I64Const(0);
    Fn.Return();

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Quiet);
    Fn.LocalGet(Lhs);
    Fn.LocalGet(Rhs);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // Binary arithmetic: F80Add, F80Sub, F80Mul, F80Div
  // (param 0: i64 frame, param 1: i32 op, param 2: v128 lhs, param 3: v128 rhs) -> (result v128)
  CodeEmitter::FunctionType Type {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
    {CodeEmitter::ValType::V128}};
  CodeEmitter::FunctionEmitter Fn {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
    {CodeEmitter::ValType::I32, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
  constexpr uint32_t Frame = 0, Op = 1, Lhs = 2, Rhs = 3;
  constexpr uint32_t FCW = 4;
  constexpr uint32_t SigA = 5, SeA = 6, ExpA = 7;
  ApplyAddressMode(Fn);
  constexpr uint32_t SigB = 8, SeB = 9, ExpB = 10;
  constexpr uint32_t BitsA = 11, BitsB = 12, ResBits = 13;
  constexpr uint32_t Bits32A = 14, Bits32B = 15, ResBits32 = 16;
  constexpr uint32_t T0 = 17, T1 = 18, T2 = 19, T3 = 20, T4 = 21, T5 = 22;

  Require(Fn.Block(), "Wasm64 F80Bin miss block");

  // Require sticky PE already set + RN rounding + all 6 x87 exceptions masked.
  Fn.LocalGet(Frame);
  Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80Bin load PE");
  Fn.I32Eqz();
  Fn.LocalGet(Frame);
  Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80Bin load FCW");
  Fn.LocalTee(FCW);
  Fn.I32Const(0x0C3F);
  Fn.I32And();
  Fn.I32Const(0x003F);
  Fn.I32Ne();
  Fn.I32Or();
  BranchIfMiss(Fn, 0, "Wasm64 F80Bin FCW/PE mismatch");

  Fn.LocalGet(Lhs);
  Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Bin SigA");
  Fn.LocalSet(SigA);
  Fn.LocalGet(Lhs);
  Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Bin SeA");
  Fn.I64Const(0xFFFF);
  Fn.I64And();
  Fn.LocalTee(SeA);
  Fn.I64Const(0x7FFF);
  Fn.I64And();
  Fn.LocalSet(ExpA);

  Fn.LocalGet(Rhs);
  Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Bin SigB");
  Fn.LocalSet(SigB);
  Fn.LocalGet(Rhs);
  Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Bin SeB");
  Fn.I64Const(0xFFFF);
  Fn.I64And();
  Fn.LocalTee(SeB);
  Fn.I64Const(0x7FFF);
  Fn.I64And();
  Fn.LocalSet(ExpB);

  if (Kind == WasmFastMemKind::F80Div) {
    Fn.LocalGet(ExpB);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 F80Div zero/denormal divisor fallback");
  }

  // Extract PC = (FCW >> 8) & 3 into FCW.
  Fn.LocalGet(FCW);
  Fn.I32Const(8);
  Fn.I32ShrU();
  Fn.I32Const(3);
  Fn.I32And();
  Fn.LocalSet(FCW);

  // Case 1: PC == 2 (53-bit double precision — Windows MSVCRT default).
  Fn.LocalGet(FCW);
  Fn.I32Const(2);
  Fn.I32Eq();
  Fn.If();
    auto EmitLoadExactF64Bits = [&](uint32_t ExpL, uint32_t SigL, uint32_t SeL, uint32_t OutBitsL) {
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 denormal fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalSet(OutBitsL);
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.LocalGet(ExpL);
        Fn.I64Const(15983);
        Fn.I64Sub();
        Fn.I64Const(800);
        Fn.I64GtU();
        Fn.I32Or();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 range/prec fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalGet(ExpL);
        Fn.I64Const(15360);
        Fn.I64Sub();
        Fn.I64Const(52);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(SigL);
        Fn.I64Const(11);
        Fn.I64ShrU();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Or();
        Fn.LocalSet(OutBitsL);
      Fn.End();
    };
    EmitLoadExactF64Bits(ExpA, SigA, SeA, BitsA);
    EmitLoadExactF64Bits(ExpB, SigB, SeB, BitsB);

    Fn.LocalGet(BitsA);
    Fn.F64ReinterpretI64();
    Fn.LocalGet(BitsB);
    Fn.F64ReinterpretI64();
    switch (Kind) {
    case WasmFastMemKind::F80Add: Fn.F64Add(); break;
    case WasmFastMemKind::F80Sub: Fn.F64Sub(); break;
    case WasmFastMemKind::F80Mul: Fn.F64Mul(); break;
    case WasmFastMemKind::F80Div: Fn.F64Div(); break;
    default: Require(false, "Wasm64 unexpected x87 binary kind"); break;
    }
    Fn.I64ReinterpretF64();
    Fn.LocalTee(ResBits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(ResBits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(SigA);

    Fn.LocalGet(ResBits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalSet(SeA);

    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(SigA);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 subnormal result fallback");
      EmitPackExt80Return(Fn, SigA, SeA);
    Fn.End();

    Fn.LocalGet(ExpA);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 1, "Wasm64 F80Bin f64 inf/nan result fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(SigA);
    Fn.I64Const(11);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(SigA);

    Fn.LocalGet(SeA);
    Fn.LocalGet(ExpA);
    Fn.I64Const(15360);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(SeA);
    EmitPackExt80Return(Fn, SigA, SeA);
  Fn.End();

  // Case 2: PC == 0 (24-bit single precision — Direct3D 9 default).
  Fn.LocalGet(FCW);
  Fn.I32Eqz();
  Fn.If();
    auto EmitLoadExactF32Bits = [&](uint32_t ExpL, uint32_t SigL, uint32_t SeL, uint32_t OutBitsL) {
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 denormal fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(31);
        Fn.I64Shl();
        Fn.I32WrapI64();
        Fn.LocalSet(OutBitsL);
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x800000FFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.LocalGet(ExpL);
        Fn.I64Const(16333);
        Fn.I64Sub();
        Fn.I64Const(100);
        Fn.I64GtU();
        Fn.I32Or();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 range/prec fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(31);
        Fn.I64Shl();
        Fn.LocalGet(ExpL);
        Fn.I64Const(16256);
        Fn.I64Sub();
        Fn.I64Const(23);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(SigL);
        Fn.I64Const(40);
        Fn.I64ShrU();
        Fn.I64Const(0x7FFFFF);
        Fn.I64And();
        Fn.I64Or();
        Fn.I32WrapI64();
        Fn.LocalSet(OutBitsL);
      Fn.End();
    };
    EmitLoadExactF32Bits(ExpA, SigA, SeA, Bits32A);
    EmitLoadExactF32Bits(ExpB, SigB, SeB, Bits32B);

    Fn.LocalGet(Bits32A);
    Fn.F32ReinterpretI32();
    Fn.LocalGet(Bits32B);
    Fn.F32ReinterpretI32();
    switch (Kind) {
    case WasmFastMemKind::F80Add: Fn.F32Add(); break;
    case WasmFastMemKind::F80Sub: Fn.F32Sub(); break;
    case WasmFastMemKind::F80Mul: Fn.F32Mul(); break;
    case WasmFastMemKind::F80Div: Fn.F32Div(); break;
    default: Require(false, "Wasm64 unexpected x87 binary kind"); break;
    }
    Fn.I32ReinterpretF32();
    Fn.LocalTee(ResBits32);
    Fn.I32Const(23);
    Fn.I32ShrU();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.I64ExtendI32U();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(ResBits32);
    Fn.I32Const(0x7FFFFF);
    Fn.I32And();
    Fn.I64ExtendI32U();
    Fn.LocalSet(SigA);

    Fn.LocalGet(ResBits32);
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.I32Const(15);
    Fn.I32Shl();
    Fn.I64ExtendI32U();
    Fn.LocalSet(SeA);

    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(SigA);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 subnormal result fallback");
      EmitPackExt80Return(Fn, SigA, SeA);
    Fn.End();

    Fn.LocalGet(ExpA);
    Fn.I64Const(0xFF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 1, "Wasm64 F80Bin f32 inf/nan result fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(SigA);
    Fn.I64Const(40);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(SigA);

    Fn.LocalGet(SeA);
    Fn.LocalGet(ExpA);
    Fn.I64Const(16256);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(SeA);
    EmitPackExt80Return(Fn, SigA, SeA);
  Fn.End();

  // Case 3: PC == 3 (64-bit extended precision — Linux default).
  if (Kind == WasmFastMemKind::F80Mul || Kind == WasmFastMemKind::F80Add || Kind == WasmFastMemKind::F80Sub) {
    Fn.LocalGet(FCW);
    Fn.I32Const(3);
    Fn.I32Eq();
    Fn.If();
      // Require both operands to be normalized finite non-zero numbers:
      // 1 <= Exp <= 0x7FFE and integer bit (1<<63) set in Sig.
      Fn.LocalGet(ExpA);
      Fn.I64Const(1);
      Fn.I64Sub();
      Fn.I64Const(0x7FFD);
      Fn.I64GtU();

      Fn.LocalGet(ExpB);
      Fn.I64Const(1);
      Fn.I64Sub();
      Fn.I64Const(0x7FFD);
      Fn.I64GtU();
      Fn.I32Or();

      Fn.LocalGet(SigA);
      Fn.LocalGet(SigB);
      Fn.I64And();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
      Fn.I64And();
      Fn.I64Eqz();
      Fn.I32Or();
      BranchIfMiss(Fn, 1, "Wasm64 F80Bin ext80 non-normal fallback");

      auto EmitExt80RNERound = [&](uint32_t SigL, uint32_t RemL, uint32_t ExpL) {
        // RoundUp = (Rem > 0x8000000000000000) | ((Rem == 0x8000000000000000) & (Sig & 1))
        Fn.LocalGet(RemL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64GtU();
        Fn.LocalGet(RemL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Eq();
        Fn.LocalGet(SigL);
        Fn.I32WrapI64();
        Fn.I32Const(1);
        Fn.I32And();
        Fn.I32And();
        Fn.I32Or();
        Fn.If();
          Fn.LocalGet(SigL);
          Fn.I64Const(1);
          Fn.I64Add();
          Fn.LocalTee(SigL);
          Fn.I64Eqz();
          Fn.If();
            Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
            Fn.LocalSet(SigL);
            Fn.LocalGet(ExpL);
            Fn.I64Const(1);
            Fn.I64Add();
            Fn.LocalSet(ExpL);
          Fn.End();
        Fn.End();
      };

      if (Kind == WasmFastMemKind::F80Mul) {
        // Sign = (SeA ^ SeB) & 0x8000 -> T5
        Fn.LocalGet(SeA);
        Fn.LocalGet(SeB);
        Fn.I64Xor();
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.LocalSet(T5);

        // ExpRes = ExpA + ExpB - 16383 -> ExpA
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Add();
        Fn.I64Const(16383);
        Fn.I64Sub();
        Fn.LocalSet(ExpA);

        // 64x64 -> 128: A0=BitsA, A1=BitsB, B0=ResBits, B1=T0
        Fn.LocalGet(SigA);
        Fn.I64Const(0xFFFFFFFF);
        Fn.I64And();
        Fn.LocalSet(BitsA);
        Fn.LocalGet(SigA);
        Fn.I64Const(32);
        Fn.I64ShrU();
        Fn.LocalSet(BitsB);
        Fn.LocalGet(SigB);
        Fn.I64Const(0xFFFFFFFF);
        Fn.I64And();
        Fn.LocalSet(ResBits);
        Fn.LocalGet(SigB);
        Fn.I64Const(32);
        Fn.I64ShrU();
        Fn.LocalSet(T0);

        // P00 -> T1, P01 -> T2, P10 -> T3, P11 -> T4
        Fn.LocalGet(BitsA); Fn.LocalGet(ResBits); Fn.I64Mul(); Fn.LocalSet(T1);
        Fn.LocalGet(BitsA); Fn.LocalGet(T0); Fn.I64Mul(); Fn.LocalSet(T2);
        Fn.LocalGet(BitsB); Fn.LocalGet(ResBits); Fn.I64Mul(); Fn.LocalSet(T3);
        Fn.LocalGet(BitsB); Fn.LocalGet(T0); Fn.I64Mul(); Fn.LocalSet(T4);

        // Mid = (P00 >> 32) + (P01 & 0xFFFFFFFF) + (P10 & 0xFFFFFFFF) -> BitsA
        Fn.LocalGet(T1); Fn.I64Const(32); Fn.I64ShrU();
        Fn.LocalGet(T2); Fn.I64Const(0xFFFFFFFF); Fn.I64And(); Fn.I64Add();
        Fn.LocalGet(T3); Fn.I64Const(0xFFFFFFFF); Fn.I64And(); Fn.I64Add();
        Fn.LocalSet(BitsA);

        // Lo = (P00 & 0xFFFFFFFF) | (Mid << 32) -> SigB
        Fn.LocalGet(T1); Fn.I64Const(0xFFFFFFFF); Fn.I64And();
        Fn.LocalGet(BitsA); Fn.I64Const(32); Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalSet(SigB);

        // Hi = P11 + (P01 >> 32) + (P10 >> 32) + (Mid >> 32) -> SigA
        Fn.LocalGet(T4);
        Fn.LocalGet(T2); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalGet(T3); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalGet(BitsA); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalTee(SigA);

        // If Hi < 0 (i.e. bit 63 set): ExpA += 1; else shift (Hi, Lo) left by 1.
        Fn.I64Const(0);
        Fn.I64LtS();
        Fn.If();
          Fn.LocalGet(ExpA);
          Fn.I64Const(1);
          Fn.I64Add();
          Fn.LocalSet(ExpA);
        Fn.Else();
          Fn.LocalGet(SigA); Fn.I64Const(1); Fn.I64Shl();
          Fn.LocalGet(SigB); Fn.I64Const(63); Fn.I64ShrU();
          Fn.I64Or();
          Fn.LocalSet(SigA);
          Fn.LocalGet(SigB); Fn.I64Const(1); Fn.I64Shl();
          Fn.LocalSet(SigB);
        Fn.End();

        EmitExt80RNERound(SigA, SigB, ExpA);

        Fn.LocalGet(ExpA);
        Fn.I64Const(1);
        Fn.I64Sub();
        Fn.I64Const(0x7FFD);
        Fn.I64GtU();
        BranchIfMiss(Fn, 1, "Wasm64 F80Mul ext80 range fallback");

        Fn.LocalGet(T5);
        Fn.LocalGet(ExpA);
        Fn.I64Or();
        Fn.LocalSet(SeA);
        EmitPackExt80Return(Fn, SigA, SeA);
      } else {
        if (Kind == WasmFastMemKind::F80Sub) {
          Fn.LocalGet(SeB);
          Fn.I64Const(0x8000);
          Fn.I64Xor();
          Fn.LocalSet(SeB);
        }

        // Ensure |A| >= |B| by swapping if ExpA < ExpB || (ExpA == ExpB && SigA < SigB).
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64LtU();
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Eq();
        Fn.LocalGet(SigA);
        Fn.LocalGet(SigB);
        Fn.I64LtU();
        Fn.I32And();
        Fn.I32Or();
        Fn.If();
          Fn.LocalGet(ExpA); Fn.LocalGet(ExpB); Fn.LocalSet(ExpA); Fn.LocalSet(ExpB);
          Fn.LocalGet(SigA); Fn.LocalGet(SigB); Fn.LocalSet(SigA); Fn.LocalSet(SigB);
          Fn.LocalGet(SeA); Fn.LocalGet(SeB); Fn.LocalSet(SeA); Fn.LocalSet(SeB);
        Fn.End();

        // Diff = ExpA - ExpB -> T0
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Sub();
        Fn.LocalSet(T0);

        // Align B into (T1 = SigB_aligned, T2 = Rem).
        Fn.LocalGet(T0);
        Fn.I64Eqz();
        Fn.If();
          Fn.LocalGet(SigB); Fn.LocalSet(T1);
          Fn.I64Const(0); Fn.LocalSet(T2);
        Fn.Else();
          Fn.LocalGet(T0);
          Fn.I64Const(64);
          Fn.I64LtU();
          Fn.If();
            Fn.LocalGet(SigB); Fn.LocalGet(T0); Fn.I64ShrU(); Fn.LocalSet(T1);
            Fn.LocalGet(SigB); Fn.I64Const(64); Fn.LocalGet(T0); Fn.I64Sub(); Fn.I64Shl(); Fn.LocalSet(T2);
          Fn.Else();
            Fn.I64Const(0); Fn.LocalSet(T1);
            Fn.LocalGet(T0);
            Fn.I64Const(64);
            Fn.I64Eq();
            Fn.If();
              Fn.LocalGet(SigB); Fn.LocalSet(T2);
            Fn.Else();
              Fn.I64Const(1); Fn.LocalSet(T2);
            Fn.End();
          Fn.End();
        Fn.End();

        // Same sign vs opposite sign:
        Fn.LocalGet(SeA);
        Fn.LocalGet(SeB);
        Fn.I64Xor();
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.I64Eqz();
        Fn.If();
          // Same sign: Sum = SigA + T1 -> T3; Carry = (Sum < SigA)
          Fn.LocalGet(SigA);
          Fn.LocalGet(T1);
          Fn.I64Add();
          Fn.LocalTee(T3);
          Fn.LocalGet(SigA);
          Fn.I64LtU();
          Fn.If();
            // Rem = (T3 << 63) | (T2 >> 1) | (T2 != 0)
            Fn.LocalGet(T3); Fn.I64Const(63); Fn.I64Shl();
            Fn.LocalGet(T2); Fn.I64Const(1); Fn.I64ShrU(); Fn.I64Or();
            Fn.LocalGet(T2); Fn.I64Eqz(); Fn.I32Eqz(); Fn.I64ExtendI32U(); Fn.I64Or();
            Fn.LocalSet(T2);
            Fn.LocalGet(T3); Fn.I64Const(1); Fn.I64ShrU();
            Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
            Fn.I64Or();
            Fn.LocalSet(T3);
            Fn.LocalGet(ExpA); Fn.I64Const(1); Fn.I64Add(); Fn.LocalSet(ExpA);
          Fn.End();
          Fn.LocalGet(T3); Fn.LocalSet(SigA);
        Fn.Else();
          // Opposite sign: exact cancellation -> fallback
          Fn.LocalGet(T0);
          Fn.I64Eqz();
          Fn.LocalGet(SigA);
          Fn.LocalGet(SigB);
          Fn.I64Eq();
          Fn.I32And();
          BranchIfMiss(Fn, 2, "Wasm64 F80Add/Sub exact cancellation fallback");

          // Borrow = (T2 != 0), Sub = SigA - T1 - Borrow -> SigA; Rem = 0 - T2 -> T2
          Fn.LocalGet(SigA);
          Fn.LocalGet(T1);
          Fn.I64Sub();
          Fn.LocalGet(T2);
          Fn.I64Eqz();
          Fn.I32Eqz();
          Fn.I64ExtendI32U();
          Fn.I64Sub();
          Fn.LocalTee(SigA);

          Fn.I64Eqz();
          BranchIfMiss(Fn, 2, "Wasm64 F80Add/Sub zero mantissa fallback");

          Fn.I64Const(0);
          Fn.LocalGet(T2);
          Fn.I64Sub();
          Fn.LocalSet(T2);

          // Normalize via clz(SigA) -> T4
          Fn.LocalGet(SigA);
          Fn.I64Clz();
          Fn.LocalTee(T4);
          Fn.I64Eqz();
          Fn.I32Eqz();
          Fn.If();
            Fn.LocalGet(T4);
            Fn.LocalGet(ExpA);
            Fn.I64GeU();
            BranchIfMiss(Fn, 3, "Wasm64 F80Add/Sub subnormal fallback");

            Fn.LocalGet(ExpA);
            Fn.LocalGet(T4);
            Fn.I64Sub();
            Fn.LocalSet(ExpA);

            Fn.LocalGet(SigA); Fn.LocalGet(T4); Fn.I64Shl();
            Fn.LocalGet(T2); Fn.I64Const(64); Fn.LocalGet(T4); Fn.I64Sub(); Fn.I64ShrU();
            Fn.I64Or();
            Fn.LocalSet(SigA);

            Fn.LocalGet(T2); Fn.LocalGet(T4); Fn.I64Shl();
            Fn.LocalSet(T2);
          Fn.End();
        Fn.End();

        EmitExt80RNERound(SigA, T2, ExpA);

        Fn.LocalGet(ExpA);
        Fn.I64Const(1);
        Fn.I64Sub();
        Fn.I64Const(0x7FFD);
        Fn.I64GtU();
        BranchIfMiss(Fn, 1, "Wasm64 F80Add/Sub ext80 range fallback");

        Fn.LocalGet(SeA);
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.LocalGet(ExpA);
        Fn.I64Or();
        Fn.LocalSet(SeA);
        EmitPackExt80Return(Fn, SigA, SeA);
      }
    Fn.End();
  }

  Fn.End(); // miss
  Fn.LocalGet(Frame);
  Fn.LocalGet(Op);
  Fn.LocalGet(Lhs);
  Fn.LocalGet(Rhs);
  Fn.Call(FallbackLocalImport);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildFlushDeferredR11Helper(bool UseMem32Table32 = false) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  Type.Results = {CodeEmitter::ValType::I64};

  CodeEmitter::FunctionEmitter Fn(Type.Params, {CodeEmitter::ValType::I64},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0;
  constexpr uint32_t PackedSysFlags = 1;
  constexpr uint32_t RawDeferred = 2;
  constexpr uint32_t Tmp = 3;
  constexpr uint32_t R11Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);

  Fn.LocalGet(PackedSysFlags);

  // Extract NZCV (bits 32..63).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(32);
  Fn.I64ShrU();
  Fn.LocalTee(Tmp);
  Fn.I64Const(0xC0000000LL);
  Fn.I64And();
  Fn.I64Const(24);
  Fn.I64ShrU();
  Fn.I64Or();
  Fn.LocalGet(Tmp);
  Fn.I64Const(0x10000000LL);
  Fn.I64And();
  Fn.I64Const(17);
  Fn.I64ShrU();
  Fn.I64Or();
  Fn.LocalGet(Tmp);
  Fn.I64Const(29);
  Fn.I64ShrU();
  Fn.I64Const(1);
  Fn.I64Xor();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.I64Or();

  // Extract PF (bits 8..15).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(8);
  Fn.I64ShrU();
  Fn.I64Const(0xFF);
  Fn.I64And();
  Fn.I64Popcnt();
  Fn.I64Const(1);
  Fn.I64Xor();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.I64Const(2);
  Fn.I64Shl();
  Fn.I64Or();

  // Extract AF (bit 4).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(16);
  Fn.I64And();
  Fn.I64Or();

  Fn.LocalSet(Tmp);
  Fn.LocalGet(State);
  Fn.LocalGet(Tmp);
  Require(Fn.I64Store(R11Offset), "Wasm64 helper could not store deferred syscall R11");
  Fn.LocalGet(Tmp);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
}

WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32 = false, bool SinkSnapshotLocation = false);
#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
WasmCompiledInternalHelper BuildFastMemHelperWithSharedProbe(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation, uint32_t SharedProbeFuncIdx);
#endif

const WasmCompiledInternalHelper& GetCachedFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32 = false, bool SinkSnapshotLocation = false) {
  thread_local fextl::vector<std::pair<uint64_t, WasmCompiledInternalHelper>> Cache;
  const uint64_t Key = (static_cast<uint64_t>(Kind) << 35) |
                       (static_cast<uint64_t>(SinkSnapshotLocation ? 1u : 0u) << 34) |
                       (static_cast<uint64_t>(UseMem32Table32 ? 1u : 0u) << 33) |
                       (static_cast<uint64_t>(Is32BitFlat ? 1u : 0u) << 32) |
                       static_cast<uint64_t>(FallbackLocalImport);
  for (const auto& [K, H] : Cache) {
    if (K == Key) {
      return H;
    }
  }
  auto Built = BuildFastMemHelper(Kind, FallbackLocalImport, Is32BitFlat, UseMem32Table32, SinkSnapshotLocation);
  if (Cache.size() >= 128u) {
    Cache.clear();
  }
  Cache.emplace_back(Key, std::move(Built));
  return Cache.back().second;
}

WasmCompiledInternalHelper BuildInlineTlbProbeHelper(bool UseMem32Table32 = false) {
  // Module-internal hash-TLB probe lifted verbatim from wafex's own
  // GuestMemoryOps.cpp:EmitInlineTLBCheckToMiss (clean-room, zero ABI change).
  // w64: (addr:i64, cachePtr:i64, permMask:i64, expectedTag:i64, maxOff:i64) -> entryPtr:i64 (0 on miss)
  // w32 (C1-w154): wraps entryPtr ONCE and returns entry32:i32 (0 on miss), eliminating
  //   1 wrap inside the probe + 2 wraps in UseL0Mru callers (+ WrapOneValueStoreAddr on stores).
  constexpr uint32_t EntryGuestPage = 128;
  constexpr uint32_t EntryPerms = 144;
  constexpr uint32_t IndexMask = 524256; // (16384 - 1) * 32
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
                 CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  const auto ResType = UseMem32Table32 ? CodeEmitter::ValType::I32 : CodeEmitter::ValType::I64;
  Type.Results = {ResType};
  CodeEmitter::FunctionEmitter Fn(Type.Params, {ResType},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I64});
  }
  constexpr uint32_t Addr = 0, CachePtr = 1, PermMask = 2, ExpectedTag = 3, MaxOff = 4, EntryLocal = 5;

  auto EmitZeroReturn = [&]() {
    if (UseMem32Table32) {
      Fn.I32Const(0);
    } else {
      Fn.I64Const(0);
    }
    Fn.Return();
  };

  Fn.LocalGet(CachePtr);
  Fn.I64Eqz();
  Fn.IfUnlikely();
  EmitZeroReturn();
  Fn.End();

  Fn.LocalGet(CachePtr);
  Fn.LocalGet(Addr);
  Fn.I64Const(7);
  Fn.I64ShrU();
  Fn.LocalGet(Addr);
  Fn.I64Const(21);
  Fn.I64ShrU();
  Fn.I64Xor();
  Fn.I64Const(IndexMask);
  Fn.I64And();
  Fn.I64Add();
  if (UseMem32Table32) {
    Fn.I32WrapI64();
  }
  Fn.LocalTee(EntryLocal);
  Require(Fn.I64Load(EntryPerms, 3), "inline TLB helper load perms");
  Fn.LocalGet(PermMask);
  Fn.I64And();
  Fn.LocalGet(ExpectedTag);
  Fn.I64Ne();
  Fn.IfUnlikely();
  EmitZeroReturn();
  Fn.End();

  Fn.LocalGet(Addr);
  Fn.LocalGet(EntryLocal);
  Require(Fn.I64Load(EntryGuestPage, 3), "inline TLB helper load GuestPage");
  Fn.I64Sub();
  Fn.LocalGet(MaxOff);
  Fn.I64GtU();
  Fn.IfUnlikely();
  EmitZeroReturn();
  Fn.End();

  Fn.LocalGet(EntryLocal);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildInlineTlbProbeAddr32Helper() {
  // w32-only variant of BuildInlineTlbProbeHelper: caches i32 entry pointer once,
  // computes low-32 host address = (i32)HostDelta + (i32)addr (exact mod 2^32 in
  // memory32 < 4 GiB), and returns 0 on miss (or zero hostPtr safe fallthrough).
  constexpr uint32_t EntryGuestPage = 128;
  constexpr uint32_t EntryPerms = 144;
  constexpr uint32_t EntryHostDelta = 152;
  constexpr uint32_t IndexMask = 524256; // (16384 - 1) * 32
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
                 CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  Type.Results = {CodeEmitter::ValType::I32};
  CodeEmitter::FunctionEmitter Fn(Type.Params, {CodeEmitter::ValType::I32},
                                  CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
  Fn.SetAddressMode(CodeEmitter::ModuleConfig {
      CodeEmitter::TableIndexWidth::I32,
      CodeEmitter::MemoryAddressWidth::I64});
  constexpr uint32_t Addr = 0, CachePtr = 1, PermMask = 2, ExpectedTag = 3, MaxOff = 4, Entry32 = 5;

  Fn.LocalGet(CachePtr);
  Fn.I64Eqz();
  Fn.IfUnlikely();
  Fn.I32Const(0);
  Fn.Return();
  Fn.End();

  Fn.LocalGet(CachePtr);
  Fn.LocalGet(Addr);
  Fn.I64Const(7);
  Fn.I64ShrU();
  Fn.LocalGet(Addr);
  Fn.I64Const(21);
  Fn.I64ShrU();
  Fn.I64Xor();
  Fn.I64Const(IndexMask);
  Fn.I64And();
  Fn.I64Add();
  Fn.I32WrapI64();
  Fn.LocalTee(Entry32);
  Require(Fn.I64Load(EntryPerms, 3), "inline TLB addr32 helper load perms");
  Fn.LocalGet(PermMask);
  Fn.I64And();
  Fn.LocalGet(ExpectedTag);
  Fn.I64Ne();
  Fn.IfUnlikely();
  Fn.I32Const(0);
  Fn.Return();
  Fn.End();

  Fn.LocalGet(Addr);
  Fn.LocalGet(Entry32);
  Require(Fn.I64Load(EntryGuestPage, 3), "inline TLB addr32 helper load GuestPage");
  Fn.I64Sub();
  Fn.LocalGet(MaxOff);
  Fn.I64GtU();
  Fn.IfUnlikely();
  Fn.I32Const(0);
  Fn.Return();
  Fn.End();

  Fn.LocalGet(Entry32);
  Require(Fn.I32Load(EntryHostDelta, 2), "inline TLB addr32 helper load HostDelta low32");
  Fn.LocalGet(Addr);
  Fn.I32WrapI64();
  Fn.I32Add();
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildFlushSubnormalsHelper(bool IsF32, bool UseMem32Table32 = false) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::V128};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(Type.Params, {},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
  }
  EmitFlushSubnormalsToZero(Fn, 0, IsF32);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

constexpr uint64_t MakeSSEFaultRecord(uint8_t SiCode) noexcept {
  return uint64_t {1} | (uint64_t {SIGFPE} << 8) | (uint64_t {19} << 16) | (uint64_t {SiCode} << 24);
}

void EmitStoreSSEFaultFromPending(CodeEmitter::FunctionEmitter& Fn, uint32_t State, uint32_t Pending, uint32_t OutFlagOrZero,
                                  uint32_t FaultRecTmp, bool ReturnBool) {
  constexpr uint32_t FaultOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData);
  constexpr uint32_t FaultAddrOffset = FaultOffset + offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultAddress);
  auto EmitSelect = [&](uint32_t Mask, uint8_t SiCode) {
    Fn.LocalGet(Pending);
    Fn.I32Const(static_cast<int32_t>(Mask));
    Fn.I32And();
    Fn.If();
    Fn.I64Const(std::bit_cast<int64_t>(MakeSSEFaultRecord(SiCode)));
    Fn.LocalSet(FaultRecTmp);
    Fn.Else();
  };
  Fn.I64Const(0);
  Fn.LocalSet(FaultRecTmp);
  EmitSelect(1U, FPE_FLTINV);
  EmitSelect(4U, FPE_FLTDIV);
  EmitSelect(8U, FPE_FLTOVF);
  EmitSelect((1U << 1) | (1U << 4), FPE_FLTUND);
  Fn.LocalGet(Pending);
  Fn.I32Const(32);
  Fn.I32And();
  Fn.If();
  Fn.I64Const(std::bit_cast<int64_t>(MakeSSEFaultRecord(FPE_FLTRES)));
  Fn.LocalSet(FaultRecTmp);
  Fn.End();
  Fn.End();
  Fn.End();
  Fn.End();
  Fn.End();
  (void)OutFlagOrZero;

  Fn.LocalGet(FaultRecTmp);
  Fn.I64Eqz();
  Fn.I32Eqz();
  Fn.If();
  Fn.LocalGet(State);
  Fn.LocalGet(FaultRecTmp);
  Require(Fn.I64Store(FaultOffset, 3), "Wasm64 SSE fault helper could not store SynchronousFaultData");
  Fn.LocalGet(State);
  Fn.I64Const(0);
  Require(Fn.I64Store(FaultAddrOffset, 3), "Wasm64 SSE fault helper could not store FaultAddress");
  if (ReturnBool) {
    Fn.I32Const(1);
    Fn.Return();
  }
  Fn.End();
}

WasmCompiledInternalHelper BuildSSEExceptionCheckHelper(bool UseMem32Table32 = false) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  Type.Results = {CodeEmitter::ValType::I32};
  CodeEmitter::FunctionEmitter Fn(Type.Params,
                                  {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
                                   CodeEmitter::ValType::I64},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0;
  constexpr uint32_t Flags = 1;
  constexpr uint32_t Mxcsr = 2;
  constexpr uint32_t Unmasked = 3;
  constexpr uint32_t Pending = 4;
  constexpr uint32_t FaultRec = 5;
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  Fn.LocalGet(State);
  Require(Fn.I32Load(MXCSROffset, 2), "Wasm64 SSEExceptionCheck could not load MXCSR");
  Fn.LocalTee(Mxcsr);
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(-1);
  Fn.I32Xor();
  Fn.I32Const(63);
  Fn.I32And();
  Fn.LocalTee(Unmasked);
  Fn.LocalGet(Flags);
  Fn.I32WrapI64();
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(Unmasked);
  Fn.LocalGet(Mxcsr);
  Fn.I32And();
  Fn.LocalSet(Pending);
  EmitStoreSSEFaultFromPending(Fn, State, Pending, 0, FaultRec, true);
  Fn.End();
  Fn.I32Const(0);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildVectorFloatBinarySlowHelper(bool IsF32, uint32_t FallbackLocalImport, bool UseMem32Table32 = false) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(Type.Params,
                                  {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128,
                                   CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
                                   CodeEmitter::ValType::I64},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0;
  constexpr uint32_t Op = 1;
  constexpr uint32_t VecA = 2;
  constexpr uint32_t VecB = 3;
  constexpr uint32_t OrigMxcsr = 4;
  constexpr uint32_t AggFlags = 5;
  constexpr uint32_t ResVec = 6;
  constexpr uint32_t LaneRes = 7;
  constexpr uint32_t Unmasked = 8;
  constexpr uint32_t Pending = 9;
  constexpr uint32_t FaultRec = 10;
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  const uint8_t LaneCount = IsF32 ? 4 : 2;

  Fn.LocalGet(State);
  Require(Fn.I32Load(MXCSROffset, 2), "Wasm64 VF slow helper could not snapshot MXCSR");
  Fn.LocalSet(OrigMxcsr);
  Fn.I32Const(0);
  Fn.LocalSet(AggFlags);
  Fn.LocalGet(VecA);
  Fn.LocalSet(ResVec);

  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    Fn.LocalGet(State);
    Fn.LocalGet(Op);
    Fn.LocalGet(VecA);
    if (IsF32) {
      Require(Fn.I32x4ExtractLane(Lane), "Wasm64 VF32 slow helper extract A");
      Fn.I64ExtendI32U();
    } else {
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 VF64 slow helper extract A");
    }
    Fn.LocalGet(VecB);
    if (IsF32) {
      Require(Fn.I32x4ExtractLane(Lane), "Wasm64 VF32 slow helper extract B");
      Fn.I64ExtendI32U();
    } else {
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 VF64 slow helper extract B");
    }
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(LaneRes);

    Fn.LocalGet(State);
    Fn.LocalGet(OrigMxcsr);
    Require(Fn.I32Store(MXCSROffset, 2), "Wasm64 VF slow helper restore MXCSR");

    Fn.LocalGet(ResVec);
    Fn.LocalGet(LaneRes);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 VF slow helper extract result bits");
    if (IsF32) {
      Fn.I32WrapI64();
      Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 VF32 slow helper replace result lane");
    } else {
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 VF64 slow helper replace result lane");
    }
    Fn.LocalSet(ResVec);

    Fn.LocalGet(AggFlags);
    Fn.LocalGet(LaneRes);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 VF slow helper extract flags");
    Fn.I32WrapI64();
    Fn.I32Or();
    Fn.LocalSet(AggFlags);
  }

  // Suppress post-computation OE/UE/PE if any pre-op exception is unmasked.
  Fn.LocalGet(OrigMxcsr);
  Fn.I32Const(7 << 7);
  Fn.I32And();
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(7);
  Fn.I32Xor();
  Fn.LocalGet(AggFlags);
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(AggFlags);
  Fn.I32Const(~0x38);
  Fn.I32And();
  Fn.LocalSet(AggFlags);
  Fn.End();

  Fn.LocalGet(OrigMxcsr);
  Fn.LocalGet(AggFlags);
  Fn.I32Or();
  Fn.LocalSet(Pending); // temporarily holds FinalMxcsr
  Fn.LocalGet(State);
  Fn.LocalGet(Pending);
  Require(Fn.I32Store(MXCSROffset, 2), "Wasm64 VF slow helper commit MXCSR");

  Fn.LocalGet(OrigMxcsr);
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(-1);
  Fn.I32Xor();
  Fn.I32Const(63);
  Fn.I32And();
  Fn.LocalTee(Unmasked);
  Fn.LocalGet(AggFlags);
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(Unmasked);
  Fn.LocalGet(Pending);
  Fn.I32And();
  Fn.LocalSet(Pending);
  EmitStoreSSEFaultFromPending(Fn, State, Pending, 0, FaultRec, false);
  Fn.End();

  Fn.LocalGet(ResVec);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildVectorFloatSqrtSlowHelper(bool IsF32, uint32_t FallbackLocalImport, bool UseMem32Table32 = false) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(Type.Params,
                                  {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128,
                                   CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
                                   CodeEmitter::ValType::I64},
                                  UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                                                  : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0;
  constexpr uint32_t VecA = 1;
  constexpr uint32_t OrigMxcsr = 2;
  constexpr uint32_t AggFlags = 3;
  constexpr uint32_t ResVec = 4;
  constexpr uint32_t LaneRes = 5;
  constexpr uint32_t Unmasked = 6;
  constexpr uint32_t Pending = 7;
  constexpr uint32_t FaultRec = 8;
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr int32_t SqrtOp = 4; // WasmSSEOperation::SquareRoot
  const uint8_t LaneCount = IsF32 ? 4 : 2;

  Fn.LocalGet(State);
  Require(Fn.I32Load(MXCSROffset, 2), "Wasm64 VF sqrt slow helper could not snapshot MXCSR");
  Fn.LocalSet(OrigMxcsr);
  Fn.I32Const(0);
  Fn.LocalSet(AggFlags);
  Fn.LocalGet(VecA);
  Fn.LocalSet(ResVec);

  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    Fn.LocalGet(State);
    Fn.I32Const(SqrtOp);
    Fn.LocalGet(VecA);
    if (IsF32) {
      Require(Fn.I32x4ExtractLane(Lane), "Wasm64 VF32 sqrt slow helper extract A");
      Fn.I64ExtendI32U();
    } else {
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 VF64 sqrt slow helper extract A");
    }
    Fn.I64Const(0);
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(LaneRes);

    Fn.LocalGet(State);
    Fn.LocalGet(OrigMxcsr);
    Require(Fn.I32Store(MXCSROffset, 2), "Wasm64 VF sqrt slow helper restore MXCSR");

    Fn.LocalGet(ResVec);
    Fn.LocalGet(LaneRes);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 VF sqrt slow helper extract result bits");
    if (IsF32) {
      Fn.I32WrapI64();
      Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 VF32 sqrt slow helper replace result lane");
    } else {
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 VF64 sqrt slow helper replace result lane");
    }
    Fn.LocalSet(ResVec);

    Fn.LocalGet(AggFlags);
    Fn.LocalGet(LaneRes);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 VF sqrt slow helper extract flags");
    Fn.I32WrapI64();
    Fn.I32Or();
    Fn.LocalSet(AggFlags);
  }

  Fn.LocalGet(OrigMxcsr);
  Fn.I32Const(7 << 7);
  Fn.I32And();
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(7);
  Fn.I32Xor();
  Fn.LocalGet(AggFlags);
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(AggFlags);
  Fn.I32Const(~0x38);
  Fn.I32And();
  Fn.LocalSet(AggFlags);
  Fn.End();

  Fn.LocalGet(OrigMxcsr);
  Fn.LocalGet(AggFlags);
  Fn.I32Or();
  Fn.LocalSet(Pending);
  Fn.LocalGet(State);
  Fn.LocalGet(Pending);
  Require(Fn.I32Store(MXCSROffset, 2), "Wasm64 VF sqrt slow helper commit MXCSR");

  Fn.LocalGet(OrigMxcsr);
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(-1);
  Fn.I32Xor();
  Fn.I32Const(63);
  Fn.I32And();
  Fn.LocalTee(Unmasked);
  Fn.LocalGet(AggFlags);
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(Unmasked);
  Fn.LocalGet(Pending);
  Fn.I32And();
  Fn.LocalSet(Pending);
  EmitStoreSSEFaultFromPending(Fn, State, Pending, 0, FaultRec, false);
  Fn.End();

  Fn.LocalGet(ResVec);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
static WasmCompiledInternalHelper BuildFastMemHelperImpl(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation, std::optional<uint32_t> SharedProbeFuncIdx);
WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation) {
  return BuildFastMemHelperImpl(Kind, FallbackLocalImport, Is32BitFlat, UseMem32Table32, SinkSnapshotLocation, std::nullopt);
}
WasmCompiledInternalHelper BuildFastMemHelperWithSharedProbe(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation, uint32_t SharedProbeFuncIdx) {
  return BuildFastMemHelperImpl(Kind, FallbackLocalImport, Is32BitFlat, UseMem32Table32, SinkSnapshotLocation, SharedProbeFuncIdx);
}
static WasmCompiledInternalHelper BuildFastMemHelperImpl(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation, std::optional<uint32_t> SharedProbeFuncIdx) {
#else
WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat, bool UseMem32Table32, bool SinkSnapshotLocation) {
#endif
  if (Kind == WasmFastMemKind::FlushDeferredR11) {
    return BuildFlushDeferredR11Helper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::InlineTlbProbe) {
    return BuildInlineTlbProbeHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::InlineTlbProbeAddr32) {
    return BuildInlineTlbProbeAddr32Helper();
  }
  if (Kind == WasmFastMemKind::FlushSubnormalsF32) {
    return BuildFlushSubnormalsHelper(true, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::FlushSubnormalsF64) {
    return BuildFlushSubnormalsHelper(false, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::SSEExceptionCheck) {
    return BuildSSEExceptionCheckHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatBinaryF32Slow) {
    return BuildVectorFloatBinarySlowHelper(true, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatBinaryF64Slow) {
    return BuildVectorFloatBinarySlowHelper(false, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatSqrtF32Slow) {
    return BuildVectorFloatSqrtSlowHelper(true, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatSqrtF64Slow) {
    return BuildVectorFloatSqrtSlowHelper(false, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatMinMaxF32Slow) {
    return BuildVectorFloatMinMaxSlowHelper(true, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatMinMaxF64Slow) {
    return BuildVectorFloatMinMaxSlowHelper(false, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatCompareF32Slow) {
    return BuildVectorFloatCompareSlowHelper(true, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatCompareF64Slow) {
    return BuildVectorFloatCompareSlowHelper(false, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorF32ToI32Slow) {
    return BuildVectorF32ToI32SlowHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorI32ToF32Slow) {
    return BuildVectorI32ToF32SlowHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatRoundF32Slow) {
    return BuildVectorFloatRoundSlowHelper(true, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatRoundF64Slow) {
    return BuildVectorFloatRoundSlowHelper(false, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::FusedFloatCommitStatus) {
    return BuildFusedFloatCommitStatusHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::AESSubBytesFwd) {
    return BuildAESSubBytesHelper(false, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::AESSubBytesInv) {
    return BuildAESSubBytesHelper(true, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorRecipF32) {
    return BuildVectorRecipF32Helper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorF64ToF32Slow) {
    return BuildVectorF64ToF32SlowHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorF32ToF64Slow) {
    return BuildVectorF32ToF64SlowHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorHalfNarrow) {
    return BuildVectorHalfNarrowHelper(FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::ContextClear) {
    return BuildContextClearHelper(UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorMaskedLoad) {
    return BuildVectorMaskedLoadHelper(FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorMaskedStore) {
    return BuildVectorMaskedStoreHelper(FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatAddPF32Slow) {
    return BuildVectorFloatAddPSlowHelper(true, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatAddPF64Slow) {
    return BuildVectorFloatAddPSlowHelper(false, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatAddVF32Slow) {
    return BuildVectorFloatAddVSlowHelper(true, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorFloatAddVF64Slow) {
    return BuildVectorFloatAddVSlowHelper(false, FallbackLocalImport, UseMem32Table32);
  }
  if (Kind == WasmFastMemKind::VectorGatherRestartable) {
    return BuildVectorGatherRestartableHelper(FallbackLocalImport, UseMem32Table32);
  }
  if (IsFastX87Kind(Kind)) {
    return BuildFastX87Helper(Kind, FallbackLocalImport, UseMem32Table32);
  }
  auto ApplyAddressMode = [UseMem32Table32](CodeEmitter::FunctionEmitter& Fn) {
    if (UseMem32Table32) {
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I32});
    }
  };
  const bool ProbeSpan = Kind == WasmFastMemKind::ProbeReadSpan || Kind == WasmFastMemKind::ProbeWriteSpan;
  Require(!ProbeSpan || !Is32BitFlat, "Wasm64 memory spans require the 64-bit page cache");
  const uint32_t Width = ProbeSpan ? 0 : FastMemWidth(Kind);
  const bool IsLoad = Kind == WasmFastMemKind::ProbeReadSpan || (!ProbeSpan && FastMemIsLoad(Kind));
  const bool IsVector = (Width == 16);
  const CodeEmitter::ValType ValType = IsVector ? CodeEmitter::ValType::V128 : CodeEmitter::ValType::I64;

  constexpr uint32_t FlatReadPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadStopHandlerSpillSRA);
  constexpr uint32_t FlatWritePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchSyscallHandler);
  constexpr uint32_t FlatDirtyFlagsPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTop);

  auto BranchIfMiss = [](CodeEmitter::FunctionEmitter& Fn, uint32_t Depth, const char* Msg) {
    Require(Fn.BrIfUnlikely(Depth), Msg);
  };

  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  // All fast-path pointers are published only while WasmGuestMemoryJitReadScope
  // holds this thread's reader stripe on GlobalGuestMemoryRWLock, so no writer
  // can mutate mappings, Flat32 tables, or dirty/SMC page state concurrently.
  // Neither loads nor stores need per-access atomics or LOCK XADD here.
  if (Is32BitFlat) {
    auto EmitAddressMiss = [Width](CodeEmitter::FunctionEmitter& Fn, uint32_t Addr) {
      Fn.LocalGet(Addr);
      if (Width == 1) {
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x100000000)));
        Fn.I64GeU();
      } else {
        // Discard only the Flat32 page index. High bits still reject addresses
        // outside 4 GiB, and the page offset checks the full access width.
        constexpr uint64_t HighAndOffset = UINT64_C(0xffffffff00000000) | WasmMemoryPageMask;
        Fn.I64Const(std::bit_cast<int64_t>(HighAndOffset));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize - Width));
        Fn.I64GtU();
      }
    };
    if (IsLoad) {
      // (param 0: i64 addr, param 1: i64 frame) -> (result i64|v128 val, i32 fault)
      CodeEmitter::FunctionType Type {
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
        {ValType, CodeEmitter::ValType::I32}};
      CodeEmitter::FunctionEmitter Fn {
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
        {CodeEmitter::ValType::I64}};
      ApplyAddressMode(Fn);
      constexpr uint32_t Addr = 0;
      constexpr uint32_t Frame = 1;
      constexpr uint32_t TableOrHostPage = 2;

      Require(Fn.Block(), "Wasm64 Flat32 load could not open miss block");

      // FlatReadPages[0] is guaranteed 0, so Addr < 4096 naturally misses on null HostPage.
      Fn.LocalGet(Frame);
      Require(Fn.I64Load(FlatReadPtrOffset), "Wasm64 Flat32 load could not load FlatReadPtr");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on null FlatReadPtr");

      EmitAddressMiss(Fn, Addr);
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on precondition miss");

      // HostPage = *(u64*)(FlatReadPtr + ((Addr >> 12) << 3))
      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
      Fn.I64ShrU();
      Fn.I64Const(3);
      Fn.I64Shl();
      Fn.I64Add();
      Require(Fn.I64Load(0), "Wasm64 Flat32 load could not load HostPage");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on null HostPage");

      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
      Fn.I64And();
      Fn.I64Add();
      switch (Width) {
      case 1: Require(Fn.I64Load8U(0, 0), "Wasm64 Flat32 load8"); break;
      case 2: Require(Fn.I64Load16U(0, 0), "Wasm64 Flat32 load16"); break;
      case 4: Require(Fn.I64Load32U(0, 0), "Wasm64 Flat32 load32"); break;
      case 8: Require(Fn.I64Load(0, 0), "Wasm64 Flat32 load64"); break;
      case 16: Require(Fn.V128Load(0, 0), "Wasm64 Flat32 load128"); break;
      }
      Fn.I32Const(0);
      Fn.Return();

      Fn.End(); // miss

      Fn.LocalGet(Addr);
      Fn.LocalGet(Frame);
      Fn.I32Const(static_cast<int32_t>(Width));
      Fn.Call(FallbackLocalImport);
      Fn.LocalGet(Frame);
      Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 Flat32 load could not read fault flag");
      Fn.Return();

      const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
      return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
    }

    // Flat32 Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame) -> (result i32 fault)
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64}, {CodeEmitter::ValType::I32}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                      : CodeEmitter::FunctionEmitter::LocalLayout::Declared};
    ApplyAddressMode(Fn);
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Val = 1;
    constexpr uint32_t Frame = 2;
    constexpr uint32_t TableOrHostPage = 3;
    constexpr uint32_t DirtyFlagAddr = 4;

    Require(Fn.Block(), "Wasm64 Flat32 store could not open miss block");

    // FlatWritePages[0] is guaranteed 0, so Addr < 4096 naturally misses on null HostPage.
    Fn.LocalGet(Frame);
    Require(Fn.I64Load(FlatWritePtrOffset), "Wasm64 Flat32 store could not load FlatWritePtr");
    Fn.LocalTee(TableOrHostPage);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on null FlatWritePtr");

    EmitAddressMiss(Fn, Addr);
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on precondition miss");

    // HostPage = *(u64*)(FlatWritePtr + ((Addr >> 12) << 3))
    Fn.LocalGet(TableOrHostPage);
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
    Fn.I64ShrU();
    Fn.I64Const(3);
    Fn.I64Shl();
    Fn.I64Add();
    Require(Fn.I64Load(0), "Wasm64 Flat32 store could not load HostPage");
    Fn.LocalTee(TableOrHostPage);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on null HostPage");

    // Bit 0 tags a single-observer Vulkan-tracked dirty page: mark FlatDirtyFlags[Addr >> 12] = 1
    // inline without leaving Wasm, then strip Bit 0 to obtain the 4KB-aligned HostPage.
    Fn.LocalGet(TableOrHostPage);
    Fn.I32WrapI64();
    Fn.I32Const(static_cast<int32_t>(FlatWritePageTrackedBit));
    Fn.I32And();
    Fn.IfUnlikely();
      Fn.LocalGet(Frame);
      Require(Fn.I64Load(FlatDirtyFlagsPtrOffset), "Wasm64 Flat32 store could not load FlatDirtyFlagsPtr");
      Fn.LocalTee(DirtyFlagAddr);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 Flat32 store could not branch on null FlatDirtyFlagsPtr");

      Fn.LocalGet(DirtyFlagAddr);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
      Fn.I64ShrU();
      Fn.I64Add();
      Fn.LocalTee(DirtyFlagAddr);
      Require(Fn.I32Load8U(0, 0), "Wasm64 Flat32 store could not load FlatDirtyFlag byte");
      Fn.I32Eqz();
      Fn.If();
        Fn.LocalGet(DirtyFlagAddr);
        Fn.I32Const(1);
        Require(Fn.I32Store8(0, 0), "Wasm64 Flat32 store could not mark FlatDirtyFlag byte");
      Fn.End();

      Fn.LocalGet(TableOrHostPage);
      Fn.I64Const(static_cast<int64_t>(~FlatWritePageTrackedBit));
      Fn.I64And();
      Fn.LocalSet(TableOrHostPage);
    Fn.End();

    Fn.LocalGet(TableOrHostPage);
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Add();
    Fn.LocalGet(Val);
    switch (Width) {
    case 1: Require(Fn.I64Store8(0, 0), "Wasm64 Flat32 store8"); break;
    case 2: Require(Fn.I64Store16(0, 0), "Wasm64 Flat32 store16"); break;
    case 4: Require(Fn.I64Store32(0, 0), "Wasm64 Flat32 store32"); break;
    case 8: Require(Fn.I64Store(0, 0), "Wasm64 Flat32 store64"); break;
    case 16: Require(Fn.V128Store(0, 0), "Wasm64 Flat32 store128"); break;
    }
    Fn.I32Const(0);
    Fn.Return();

    Fn.End(); // miss

    Fn.LocalGet(Addr);
    Fn.LocalGet(Val);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 Flat32 store could not read fault flag");
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // The 64-bit helpers receive hoisted PageCachePtr and SeqReadTag = ((*SeqPtr) << 32) | Read.
  // Leave the host address on the stack on a hit (i32 when UseMem32Table32 && !ProbeSpan) and preserve the original operands for the miss path.
  auto EmitPageCacheAddress = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t CacheOrEntry, uint32_t SeqReadTag, uint32_t Tlb32Local) {
    auto LoadEntryI64 = [&](uint32_t Offset, const char* Err) {
      if (UseMem32Table32) {
        Fn.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I64});
      }
      Require(Fn.I64Load(Offset), Err);
      if (UseMem32Table32) {
        ApplyAddressMode(Fn);
      }
    };
    auto LoadEntryI32 = [&](uint32_t Offset, const char* Err) {
      if (UseMem32Table32) {
        Fn.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I64});
      }
      Require(Fn.I32Load(Offset, 2), Err);
      if (UseMem32Table32) {
        ApplyAddressMode(Fn);
      }
    };
    constexpr uint32_t Addr = 0;
#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
    if (SharedProbeFuncIdx.has_value()) {
      // H2-w346 (opt-in, default OFF): reuse module-internal InlineTlbProbe /
      // InlineTlbProbeAddr32 instead of duplicating the 30-op hash-TLB lookup in
      // every local Load*/Store*/Probe*Span helper. Preserves exact PermMask,
      // ExpectedTag, MaxOff (cross-page/alignment), #PF cold miss, and w32/w64 types.
      constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
      constexpr uint32_t EntryHostDelta = Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta);
      static_assert(WasmGuestAddressSpace::Read == 1 && WasmGuestAddressSpace::Write == 2);
      const bool RequireReadAndWrite = (Kind == WasmFastMemKind::ProbeWriteSpan);
      const uint32_t RequiredPerm =
        RequireReadAndWrite ? (WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write) :
                              (IsLoad ? WasmGuestAddressSpace::Read : WasmGuestAddressSpace::Write);
      constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
      Fn.LocalGet(Addr);
      Fn.LocalGet(CacheOrEntry);
      Fn.I64Const(std::bit_cast<int64_t>(EpochMask | RequiredPerm));
      Fn.LocalGet(SeqReadTag);
      if (RequireReadAndWrite) {
        Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Write));
        Fn.I64Or();
      } else if (!IsLoad) {
        Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Read ^ WasmGuestAddressSpace::Write));
        Fn.I64Xor();
      }
      if (ProbeSpan) {
        Fn.LocalGet(1);
      } else {
        Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize - Width));
      }
      Fn.Call(*SharedProbeFuncIdx);
      if (UseMem32Table32 && !ProbeSpan) {
        // InlineTlbProbeAddr32 returns i32 hostPtr (0 on miss / safe fallthrough).
        Fn.LocalTee(Tlb32Local);
        Fn.I32Eqz();
        BranchIfMiss(Fn, 0, "Wasm64 FastMem shared TLB addr32 miss");
        Fn.LocalGet(Tlb32Local);
      } else if (UseMem32Table32) {
        // ProbeReadSpan/ProbeWriteSpan in w32 must leave i64 hostPtr on stack.
        Fn.LocalTee(Tlb32Local);
        Fn.I32Eqz();
        BranchIfMiss(Fn, 0, "Wasm64 FastMem shared TLB span entry32 miss");
        Fn.LocalGet(Addr);
        Fn.LocalGet(Tlb32Local);
        LoadEntryI64(EntryHostDelta, "Wasm64 FastMem shared TLB span HostDelta");
        Fn.I64Add();
      } else {
        // w64 InlineTlbProbe returns i64 entryPtr (0 on miss).
        Fn.LocalTee(CacheOrEntry);
        Fn.I64Eqz();
        BranchIfMiss(Fn, 0, "Wasm64 FastMem shared TLB entry64 miss");
        Fn.LocalGet(Addr);
        Fn.LocalGet(CacheOrEntry);
        LoadEntryI64(EntryHostDelta, "Wasm64 FastMem shared TLB HostDelta");
        Fn.I64Add();
      }
      return;
    }
#endif
    Fn.LocalGet(CacheOrEntry);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on missing cache");

    // WasmMemoryPageCache::Index scaled by 32 bytes directly via shifts (zero multiply).
    // Both shifts depend only on Addr. Fold the table base into memarg offsets.
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    Fn.LocalGet(CacheOrEntry);
    Fn.LocalGet(Addr);
    Fn.I64Const(WasmMemoryPageShift - Scale);
    Fn.I64ShrU();
    Fn.LocalGet(Addr);
    Fn.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Fn.I64ShrU();
    Fn.I64Xor();
    Fn.I64Const((WasmMemoryPageCacheSize - 1) * Unit);
    Fn.I64And();
    Fn.I64Add();
    if (UseMem32Table32) {
      // Cache i32.wrap_i64(entry) once for all three w32 entry loads (Perms/GuestPage/HostDelta).
      // Z3-w273: skip dead local.tee CacheOrEntry since all three loads read Tlb32Local.
      Fn.I32WrapI64();
      Fn.LocalTee(Tlb32Local);
    } else {
      Fn.LocalTee(CacheOrEntry);
    }

    // Wasm loads are little-endian. Check the entry epoch and the one
    // required permission with a single load under the JIT read scope.
    static_assert(WasmGuestAddressSpace::Read == 1 && WasmGuestAddressSpace::Write == 2);
    static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) == offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
    const bool RequireReadAndWrite = (Kind == WasmFastMemKind::ProbeWriteSpan);
    const uint32_t RequiredPerm =
      RequireReadAndWrite ? (WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write) :
                            (IsLoad ? WasmGuestAddressSpace::Read : WasmGuestAddressSpace::Write);
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    LoadEntryI64(Entries + offsetof(WasmMemoryPageCacheEntry, Perms), "Wasm64 FastMem could not load permission and epoch");
    Fn.I64Const(std::bit_cast<int64_t>(EpochMask | RequiredPerm));
    Fn.I64And();
    Fn.LocalGet(SeqReadTag);
    if (RequireReadAndWrite) {
      Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Write));
      Fn.I64Or();
    } else if (!IsLoad) {
      Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Read ^ WasmGuestAddressSpace::Write));
      Fn.I64Xor();
    }
    Fn.I64Ne();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on permission or epoch mismatch");

    // Every valid entry has GuestPage >= 4096, so unsigned subtraction also rejects Addr < 4096.
    Fn.LocalGet(Addr);
    Fn.LocalGet(UseMem32Table32 ? Tlb32Local : CacheOrEntry);
    LoadEntryI64(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage), "Wasm64 FastMem could not load GuestPage");
    Fn.I64Sub();
    if (ProbeSpan) {
      Fn.LocalGet(1); // Last legal starting offset, computed at translation time.
    } else {
      Fn.I64Const(WasmMemoryPageSize - Width);
    }
    Fn.I64GtU();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on page or width mismatch");

    if (UseMem32Table32 && !ProbeSpan) {
      Fn.LocalGet(Tlb32Local);
      LoadEntryI32(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta), "Wasm64 FastMem could not load HostDelta low32");
      Fn.LocalGet(Addr);
      Fn.I32WrapI64();
      Fn.I32Add();
    } else {
      Fn.LocalGet(Addr);
      Fn.LocalGet(UseMem32Table32 ? Tlb32Local : CacheOrEntry);
      LoadEntryI64(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta), "Wasm64 FastMem could not load HostDelta");
      Fn.I64Add();
    }
  };

  if (ProbeSpan) {
    // (addr, lastOffset, cachePtr, seqReadTag) -> translated address or zero. Never fill the
    // cache or raise a speculative fault. Misses execute the original loads.
    using VT = CodeEmitter::ValType;
    CodeEmitter::FunctionType Type {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    CodeEmitter::FunctionEmitter Fn {
      {VT::I64, VT::I64, VT::I64, VT::I64},
      UseMem32Table32 ? fextl::vector<VT> {VT::I32} : fextl::vector<VT> {}};
    ApplyAddressMode(Fn);
    Require(Fn.Block(), "Wasm64 read span could not open miss block");
    EmitPageCacheAddress(Fn, 2, 3, static_cast<uint32_t>(Type.Params.size()));
    Fn.Return();
    Fn.End();
    Fn.I64Const(0);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (IsLoad) {
    // (param 0: i64 addr, param 1: i64 frame, param 2: i64 cachePtr, param 3: i64 seqReadTag[, 4: accessPC, 5: completed]) -> (result i64|v128 val, i32 fault)
    fextl::vector<CodeEmitter::ValType> LoadParams {
      CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
    if (SinkSnapshotLocation) {
      LoadParams.push_back(CodeEmitter::ValType::I64);
      LoadParams.push_back(CodeEmitter::ValType::I64);
    }
    CodeEmitter::FunctionType Type {LoadParams, {ValType, CodeEmitter::ValType::I32}};
    CodeEmitter::FunctionEmitter Fn {
      LoadParams,
      UseMem32Table32 ? fextl::vector<CodeEmitter::ValType> {CodeEmitter::ValType::I32} : fextl::vector<CodeEmitter::ValType> {}};
    ApplyAddressMode(Fn);
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Frame = 1;
    Require(Fn.Block(), "Wasm64 FastMem load could not open miss block");
    EmitPageCacheAddress(Fn, 2, 3, static_cast<uint32_t>(Type.Params.size()));
    if (UseMem32Table32) {
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I64});
    }
    switch (Width) {
    case 1: Require(Fn.I64Load8U(0, 0), "Wasm64 FastMem load8"); break;
    case 2: Require(Fn.I64Load16U(0, 0), "Wasm64 FastMem load16"); break;
    case 4: Require(Fn.I64Load32U(0, 0), "Wasm64 FastMem load32"); break;
    case 8: Require(Fn.I64Load(0, 0), "Wasm64 FastMem load64"); break;
    case 16: Require(Fn.V128Load(0, 0), "Wasm64 FastMem load128"); break;
    }
    if (UseMem32Table32) {
      ApplyAddressMode(Fn);
    }
    Fn.I32Const(0);
    Fn.Return();

    Fn.End(); // miss

    const uint32_t Frame32 = static_cast<uint32_t>(Type.Params.size());
    if (UseMem32Table32) {
      Fn.LocalGet(Frame);
      Fn.I32WrapI64();
      Fn.LocalSet(Frame32);
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I64});
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (SinkSnapshotLocation) {
      Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
      Fn.LocalGet(4);
      Require(Fn.I64Store(SnapshotAccessPC), "Wasm64 FastMem load cold miss AccessPC");
      Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
      Fn.LocalGet(5);
      Require(Fn.I64Store(SnapshotCompleted), "Wasm64 FastMem load cold miss Completed");
    }
#endif
    Fn.LocalGet(Addr);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 FastMem load could not read fault flag");
    if (UseMem32Table32) {
      ApplyAddressMode(Fn);
    }
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // 64-bit PageCache Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame, param 3: i64 cachePtr, param 4: i64 seqReadTag[, 5: accessPC, 6: completed]) -> (result i32 fault)
  fextl::vector<CodeEmitter::ValType> StoreParams {
    CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  if (SinkSnapshotLocation) {
    StoreParams.push_back(CodeEmitter::ValType::I64);
    StoreParams.push_back(CodeEmitter::ValType::I64);
  }
  CodeEmitter::FunctionType Type {StoreParams, {CodeEmitter::ValType::I32}};
  CodeEmitter::FunctionEmitter Fn {
    StoreParams,
    UseMem32Table32 ? fextl::vector<CodeEmitter::ValType> {CodeEmitter::ValType::I32} : fextl::vector<CodeEmitter::ValType> {},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                    : CodeEmitter::FunctionEmitter::LocalLayout::Declared};
  ApplyAddressMode(Fn);
  constexpr uint32_t Addr = 0;
  constexpr uint32_t Val = 1;
  constexpr uint32_t Frame = 2;
  Require(Fn.Block(), "Wasm64 FastMem store could not open miss block");
  EmitPageCacheAddress(Fn, 3, 4, static_cast<uint32_t>(Type.Params.size()));
  Fn.LocalGet(Val);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I64});
  }
  switch (Width) {
  case 1: Require(Fn.I64Store8(0, 0), "Wasm64 FastMem store8"); break;
  case 2: Require(Fn.I64Store16(0, 0), "Wasm64 FastMem store16"); break;
  case 4: Require(Fn.I64Store32(0, 0), "Wasm64 FastMem store32"); break;
  case 8: Require(Fn.I64Store(0, 0), "Wasm64 FastMem store64"); break;
  case 16: Require(Fn.V128Store(0, 0), "Wasm64 FastMem store128"); break;
  }
  if (UseMem32Table32) {
    ApplyAddressMode(Fn);
  }
  Fn.I32Const(0);
  Fn.Return();

  Fn.End(); // miss

  const uint32_t Frame32 = static_cast<uint32_t>(Type.Params.size());
  if (UseMem32Table32) {
    Fn.LocalGet(Frame);
    Fn.I32WrapI64();
    Fn.LocalSet(Frame32);
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I64});
  }
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (SinkSnapshotLocation) {
    Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
    Fn.LocalGet(5);
    Require(Fn.I64Store(SnapshotAccessPC), "Wasm64 FastMem store cold miss AccessPC");
    Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
    Fn.LocalGet(6);
    Require(Fn.I64Store(SnapshotCompleted), "Wasm64 FastMem store cold miss Completed");
  }
#endif
  Fn.LocalGet(Addr);
  Fn.LocalGet(Val);
  Fn.LocalGet(Frame);
  Fn.I32Const(static_cast<int32_t>(Width));
  Fn.Call(FallbackLocalImport);
  Fn.LocalGet(UseMem32Table32 ? Frame32 : Frame);
  Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 FastMem store could not read fault flag");
  if (UseMem32Table32) {
    ApplyAddressMode(Fn);
  }
  Fn.Return();

  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace

void EmitFlushLocalBudget(CodeEmitter::FunctionEmitter& Function) {
  constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmBudgetLocal);
  Require(Function.I64Store32(BudgetOffset), "Wasm64 could not flush local cooperative dispatch budget");
}

void EmitFlushDeferredSyscallR11(CodeEmitter::FunctionEmitter& Function, WasmFastMemTracker* FastMem) {
  constexpr uint32_t R11Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();
  if (FastMem != nullptr) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmPackedSysFlagsLocal);
    Function.LocalGet(WasmMruWriteDeltaLocal);
    FastMem->EmitCall(Function, WasmFastMemKind::FlushDeferredR11, 0);
    Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
    Function.I64Const(0);
    Function.LocalSet(WasmMruWriteDeltaLocal);
    Function.End();
    return;
  }
  Function.LocalGet(WasmPackedSysFlagsLocal);

  // Extract NZCV (bits 32..63).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(32);
  Function.I64ShrU();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Const(0xC0000000LL);
  Function.I64And();
  Function.I64Const(24);
  Function.I64ShrU();
  Function.I64Or();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(0x10000000LL);
  Function.I64And();
  Function.I64Const(17);
  Function.I64ShrU();
  Function.I64Or();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(29);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64Xor();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Or();

  // Extract PF (bits 8..15).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(8);
  Function.I64ShrU();
  Function.I64Const(0xFF);
  Function.I64And();
  Function.I64Popcnt();
  Function.I64Const(1);
  Function.I64Xor();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Const(2);
  Function.I64Shl();
  Function.I64Or();

  // Extract AF (bit 4).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(16);
  Function.I64And();
  Function.I64Or();

  Function.LocalTee(WasmScratchLocal0);
  Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal0);
  Require(Function.I64Store(R11Offset), "Wasm64 could not store deferred syscall R11");
  Function.I64Const(0);
  Function.LocalSet(WasmMruWriteDeltaLocal);
  Function.End();
}

void EmitDirectReturnDispatch(CodeEmitter::FunctionEmitter& Function,
                              std::span<const WasmDirectModuleTarget> Targets,
                              uint32_t StateParam,
                              uint32_t RipLocal) {
  if (Targets.empty()) {
    return;
  }
  if (Targets.size() <= 3) {
    for (const auto& Target : Targets) {
      Function.LocalGet(RipLocal);
      Function.I64Const(std::bit_cast<int64_t>(Target.GuestRIP));
      Function.I64Eq();
      Function.If();
      Function.LocalGet(StateParam);
      Function.ReturnCall(Target.WasmFuncIndex);
      Function.End();
    }
    return;
  }
  const size_t Mid = Targets.size() / 2;
  Function.LocalGet(RipLocal);
  Function.I64Const(std::bit_cast<int64_t>(Targets[Mid].GuestRIP));
  Function.I64LtU();
  Function.If();
  EmitDirectReturnDispatch(Function, Targets.subspan(0, Mid), StateParam, RipLocal);
  Function.Else();
  EmitDirectReturnDispatch(Function, Targets.subspan(Mid), StateParam, RipLocal);
  Function.End();
}

void EmitTailCacheSetByteOffset(CodeEmitter::FunctionEmitter& Fn, uint32_t KeyLocal) {
  // Unified Fibonacci hash for both Pure64Bit and !Pure64Bit (fixes Compat32Tag
  // bit-63 >> 48 asymmetry vs TailCache.h and SnapshotDispatch.c):
  //   byte_off = ((key * 0x9E3779B97F4A7C15) >> 44) & ((Sets - 1) << 5)
  Fn.LocalGet(KeyLocal);
  Fn.I64Const(std::bit_cast<int64_t>(WasmTailCacheHashMul));
  Fn.I64Mul();
  Fn.I64Const(static_cast<int64_t>(WasmTailCacheByteOffsetShift));
  Fn.I64ShrU();
  Fn.I64Const(static_cast<int64_t>(WasmTailCacheSetByteMask));
  Fn.I64And();
}

template <typename EmitHitFn>
void EmitTailCacheTwoWayProbe(CodeEmitter::FunctionEmitter& Fn,
                              uint32_t FrameLocal,
                              uint32_t BasePtrLocal,
                              uint32_t KeyLocal,
                              uint32_t SlotLocal,
                              uint32_t SetByteOff,
                              std::optional<uint64_t> ConstKey,
                              EmitHitFn&& EmitHit,
                              std::optional<uint32_t> CachedEp64Local = std::nullopt,
                              bool BasePtrIsI32 = false,
                              bool CachedEpIsI32 = false,
                              bool SinkHitAfterProbe = false) {
  constexpr uint32_t GlobalTailEpochPtrOffset =
    offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite);
  constexpr uint32_t WayStride = static_cast<uint32_t>(sizeof(WasmTailCacheEntry));

  auto EmitBaseI64Load = [&](uint32_t Off, const char* Msg) {
    Fn.LocalGet(BasePtrLocal);
    Require(Fn.I64Load(Off), Msg);
  };
  const auto EnterI64MemMode = [&]() {
    if (BasePtrIsI32) {
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I64});
    }
  };
  const auto LeaveI64MemMode = [&]() {
    if (BasePtrIsI32) {
      Fn.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I32});
    }
  };

  auto EmitEpochCheckAndHit = [&](uint32_t WayOff, uint32_t MissDepth, bool EmitInlineHit) {
    EnterI64MemMode();
    EmitBaseI64Load(WayOff + offsetof(WasmTailCacheEntry, Slot),
                    "Wasm64 TailCache load Slot/Epoch");
    LeaveI64MemMode();
    Fn.LocalTee(SlotLocal);
    Fn.I64Const(32);
    Fn.I64ShrU();
    if (CachedEp64Local.has_value()) {
      Fn.LocalGet(*CachedEp64Local);
      if (!CachedEpIsI32) {
        Fn.I32WrapI64();
      }
      Fn.I64ExtendI32U();
    } else {
      Fn.LocalGet(FrameLocal);
      Require(Fn.I64Load(GlobalTailEpochPtrOffset), "Wasm64 TailCache load epoch ptr");
      Require(Fn.I64Load32U(0), "Wasm64 TailCache load epoch");
    }
    Fn.I64Ne();
    Require(Fn.BrIfUnlikely(MissDepth), "Wasm64 TailCache epoch miss");
    if (EmitInlineHit) {
      EmitHit();
    }
  };

  auto PushKey = [&]() {
    if (ConstKey.has_value()) {
      Fn.I64Const(std::bit_cast<int64_t>(*ConstKey));
    } else {
      Fn.LocalGet(KeyLocal);
    }
  };

  // C3-w181: Sink EmitHit() once past both ways (halves duplicated shift + global.set + return_call_indirect).
  // Depths when SinkHitAfterProbe: outer miss = 0 before sink block, 1 inside sink, 2 inside way0 if.
  if (SinkHitAfterProbe) {
    Require(Fn.Block(), "Wasm64 TailCache hit sink block");
  }

  // Way 0 (MRU): hot path; both ways share one 32-byte half cache line.
  EnterI64MemMode();
  EmitBaseI64Load(SetByteOff + offsetof(WasmTailCacheEntry, GuestRIP),
                  "Wasm64 TailCache load way0 GuestRIP");
  LeaveI64MemMode();
  PushKey();
  Fn.I64Eq();
  Require(Fn.IfLikely(), "Wasm64 TailCache way0 match branch");
  EmitEpochCheckAndHit(SetByteOff, SinkHitAfterProbe ? 2u : 1u, !SinkHitAfterProbe);
  if (SinkHitAfterProbe) {
    Require(Fn.Br(1), "Wasm64 TailCache way0 jump to hit sink");
  }
  Fn.End();

  // Way 1 (LRU): same 64-byte cache line (+16 B), zero Wasm writes on hit.
  EnterI64MemMode();
  EmitBaseI64Load(SetByteOff + WayStride + offsetof(WasmTailCacheEntry, GuestRIP),
                  "Wasm64 TailCache load way1 GuestRIP");
  LeaveI64MemMode();
  PushKey();
  Fn.I64Ne();
  Require(Fn.BrIfUnlikely(SinkHitAfterProbe ? 1u : 0u), "Wasm64 TailCache way1 GuestRIP miss");
  EmitEpochCheckAndHit(SetByteOff + WayStride, SinkHitAfterProbe ? 1u : 0u, !SinkHitAfterProbe);

  if (SinkHitAfterProbe) {
    Fn.End(); // hit sink: SlotLocal holds winning way's packed (epoch<<32)|slot
    EmitHit();
  }
}

// H2-w292: Out-of-line cold `ret` pop + fault + TailCache tail-call helper.
// Moves WasmFastMemLoad64 out of loop-containing functions via `return_call`
// after materializing dirty guest registers, eliminating TurboFan def-site
// caller-saved spills (e.g. vmovups [rbp-0x50], xmm0; movq [rbp-0x60], r14)
// from register-only ret-bearing inner loops.
struct ColdRetTailPlan {
  size_t LoadIdx = 0;
  size_t AddIdx = 0;
  size_t ExitIdx = 0;
  bool ShouldSkip(size_t Idx) const noexcept {
    return Idx > LoadIdx && Idx <= ExitIdx;
  }
};

// H2-w293/w295: Match a call-free block (0 or 1 load) so a 1- or 2-block natural
// loop at ANY header H (LoopStartsAtEntry, SingleLoopHeaderMultiEntry, or
// UseDispatchTable) can outline the L0/L1 MRU miss path to a cold continuation
// outside the inner call-free loop (eliminating TurboFan/Liftoff caller-saved
// register spills on L0/L1 MRU hits).
struct ZeroCallMruBlockInfo {
  size_t LoadCount = 0; // total fast-MRU mem ops (loads + stores)
  size_t LoadIdx = 0;   // index of FIRST fast-MRU mem op (retry snapshot point)
  size_t StoreCount = 0;
  size_t LastMemIdx = 0;
};

template <typename RegOnlyPred>
static std::optional<ZeroCallMruBlockInfo> MatchZeroCallMruBlock(const IR::IRListView& IR, IR::Ref BlockNode,
                                                                 RegOnlyPred&& IsRegOnly) {
  ZeroCallMruBlockInfo Info {};
  size_t Idx = 0;
  size_t Total = 0;
  bool SawWasmLoadTSO = false;
  uint32_t RealLoadCount = 0;
  std::array<size_t, 2> StoreIdxs {};
  std::array<uint32_t, 2> BaseRaws {};
  uint32_t DistinctBases = 0;
  auto TrackBase = [&](IR::OrderedNodeWrapper Addr) -> bool {
    if (Addr.IsInvalid()) {
      return true;
    }
    const IR::PhysicalRegister R = Addr.IsImmediate()
      ? IR::PhysicalRegister(Addr)
      : IR::PhysicalRegister(IR.GetNode(Addr));
    for (uint32_t i = 0; i < DistinctBases; ++i) {
      if (BaseRaws[i] == R.Raw) {
        return true;
      }
    }
    if (DistinctBases >= BaseRaws.size()) {
      return false; // H2-w306: cap at <=2 distinct bases to avoid MRU thrashing
    }
    BaseRaws[DistinctBases++] = R.Raw;
    return true;
  };
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  for (auto [Node, Header] : IR.GetCode(BlockNode)) {
    ++Total;
    // C3-w164: Allow unrolled zero-call single-page loops (e.g. libz slide_hash
    // 0x8140/0x8258/0xbfd0/0xc0f8, 28 x86 insns -> >96 FEX IR ops) up to 192 IR ops;
    // MruPlans enforces BlockGuestInsnCount <= 80, BlockPredCount, and H2-w326 invariants.
    if (Total > 192) {
      return std::nullopt;
    }
    Ops.push_back({Node, Header});
    if (Header->Op == IR::IROps::OP_LOADMEM || Header->Op == IR::IROps::OP_WASMLOADMEM ||
        Header->Op == IR::IROps::OP_LOADMEMTSO || Header->Op == IR::IROps::OP_WASMLOADMEMTSO) {
      if (Info.StoreCount > 0 || RealLoadCount >= 8) {
        return std::nullopt; // H2-w311: no load after store; <= 8 loads when read-only (stores capped at total <= 4 below)
      }
      if (Header->Op == IR::IROps::OP_WASMLOADMEMTSO) {
        SawWasmLoadTSO = true;
      }
      IR::RegClass Cls = IR::RegClass::GPR;
      IR::OrderedNodeWrapper LoadAddr {};
      if (Header->Op == IR::IROps::OP_LOADMEM) {
        const auto* Ld = IR.GetOp<IR::IROp_LoadMem>(Node);
        Cls = Ld->Class;
        LoadAddr = Ld->Addr;
      } else if (Header->Op == IR::IROps::OP_WASMLOADMEM) {
        const auto* Ld = IR.GetOp<IR::IROp_WasmLoadMem>(Node);
        Cls = Ld->Class;
        LoadAddr = Ld->Addr;
      } else if (Header->Op == IR::IROps::OP_LOADMEMTSO) {
        const auto* Ld = IR.GetOp<IR::IROp_LoadMemTSO>(Node);
        Cls = Ld->Class;
        LoadAddr = Ld->Addr;
      } else {
        const auto* Ld = IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node);
        Cls = Ld->Class;
        LoadAddr = Ld->Addr;
      }
      if (!TrackBase(LoadAddr)) {
        return std::nullopt;
      }
      if (Cls != IR::RegClass::GPR && Cls != IR::RegClass::FPR) {
        return std::nullopt;
      }
      if (Header->Size != IR::OpSize::i8Bit && Header->Size != IR::OpSize::i16Bit &&
          Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit &&
          Header->Size != IR::OpSize::i128Bit) {
        return std::nullopt;
      }
      if (Info.LoadCount == 0) {
        Info.LoadIdx = Idx;
      }
      ++RealLoadCount;
      ++Info.LoadCount;
      Info.LastMemIdx = Idx;
      ++Idx;
      continue;
    }
    if (Header->Op == IR::IROps::OP_STOREMEM || Header->Op == IR::IROps::OP_STOREMEMTSO) {
      if (Info.StoreCount >= 2 || (RealLoadCount + Info.StoreCount) >= 4) {
        return std::nullopt; // H2-w306: <= 2 stores (all after loads), <= 4 mem ops total
      }
      IR::RegClass Cls = IR::RegClass::GPR;
      IR::OrderedNodeWrapper StoreAddr {};
      if (Header->Op == IR::IROps::OP_STOREMEM) {
        const auto* St = IR.GetOp<IR::IROp_StoreMem>(Node);
        Cls = St->Class;
        StoreAddr = St->Addr;
      } else {
        const auto* St = IR.GetOp<IR::IROp_StoreMemTSO>(Node);
        Cls = St->Class;
        StoreAddr = St->Addr;
      }
      if (!TrackBase(StoreAddr)) {
        return std::nullopt;
      }
      if (Cls == IR::RegClass::GPR) {
        if (Header->Size != IR::OpSize::i8Bit && Header->Size != IR::OpSize::i16Bit &&
            Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit) {
          return std::nullopt;
        }
      } else if (Cls == IR::RegClass::FPR && Header->Op == IR::IROps::OP_STOREMEM) {
        // H2-w303: OP_STOREMEM FPR uses VectorOps.cpp MRU fast-path (incl. 128b);
        // OP_STOREMEMTSO FPR bypasses MRU fast-path and stays excluded.
        if (Header->Size != IR::OpSize::i8Bit && Header->Size != IR::OpSize::i16Bit &&
            Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit &&
            Header->Size != IR::OpSize::i128Bit) {
          return std::nullopt;
        }
      } else {
        return std::nullopt;
      }
      if (Info.LoadCount == 0) {
        Info.LoadIdx = Idx;
      }
      StoreIdxs[Info.StoreCount++] = Idx;
      ++Info.LoadCount;
      Info.LastMemIdx = Idx;
      ++Idx;
      continue;
    }
    if (Header->Op != IR::IROps::OP_RMWHANDLE && IsRegOnly(Header->Op)) {
      ++Idx;
      continue;
    }
    switch (Header->Op) {
    case IR::IROps::OP_GUESTOPCODE:
    case IR::IROps::OP_BEGINBLOCK:
    case IR::IROps::OP_ENDBLOCK:
    case IR::IROps::OP_CODEBLOCK:
    case IR::IROps::OP_DUMMY:
    case IR::IROps::OP_COPY:
    case IR::IROps::OP_LOADCONTEXT:
    case IR::IROps::OP_STORECONTEXT:
    case IR::IROps::OP_LOADDF:
    case IR::IROps::OP_CARRYINVERT:
    case IR::IROps::OP_INVALIDATEFLAGS:
    case IR::IROps::OP_CMPPAIRZ:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_VCMPLTZ:
    case IR::IROps::OP_VMOV:
    case IR::IROps::OP_VECTORIMM:
    case IR::IROps::OP_VCMPGTZ:
    case IR::IROps::OP_VCMPEQ:
    case IR::IROps::OP_VCMPGT:
    case IR::IROps::OP_VCMPEQZ:
    case IR::IROps::OP_VAND:
    case IR::IROps::OP_VANDN:
    case IR::IROps::OP_VOR:
    case IR::IROps::OP_VORN:
    case IR::IROps::OP_VNOT:
    case IR::IROps::OP_VXOR:
    case IR::IROps::OP_VADD:
    case IR::IROps::OP_VSUB:
    case IR::IROps::OP_VADDP:
    case IR::IROps::OP_VNEG:
    case IR::IROps::OP_VFADD:
    case IR::IROps::OP_VFSUB:
    case IR::IROps::OP_VFMUL:
    case IR::IROps::OP_VFMIN:
    case IR::IROps::OP_VFMAX:
    case IR::IROps::OP_VFCMPEQ:
    case IR::IROps::OP_VFCMPNEQ:
    case IR::IROps::OP_VFCMPLT:
    case IR::IROps::OP_VFCMPGT:
    case IR::IROps::OP_VFCMPLE:
    case IR::IROps::OP_VFCMPORD:
    case IR::IROps::OP_VFCMPUNO:
    case IR::IROps::OP_VFABS:
    case IR::IROps::OP_VFNEG:
    case IR::IROps::OP_VFCOPYSIGN:
    case IR::IROps::OP_VMUL:
    case IR::IROps::OP_WASMVPMULHRSW:
    case IR::IROps::OP_VSMULH:
    case IR::IROps::OP_VUMULH:
    case IR::IROps::OP_VINSGPR:
    case IR::IROps::OP_VINSELEMENT:
    case IR::IROps::OP_VDUPFROMGPR:
    case IR::IROps::OP_VEXTRACTTOGPR:
    case IR::IROps::OP_VSIGNBITMASK:
    case IR::IROps::OP_VBSL:
    case IR::IROps::OP_VUMIN:
    case IR::IROps::OP_VUMAX:
    case IR::IROps::OP_VSMIN:
    case IR::IROps::OP_VSMAX:
    case IR::IROps::OP_VSHLI:
    case IR::IROps::OP_VUSHRI:
    case IR::IROps::OP_VSSHRI:
    case IR::IROps::OP_VUSHL:
    case IR::IROps::OP_VUSHR:
    case IR::IROps::OP_VSSHR:
    case IR::IROps::OP_VZIP:
    case IR::IROps::OP_VZIP2:
    case IR::IROps::OP_VUNZIP:
    case IR::IROps::OP_VUNZIP2:
    case IR::IROps::OP_VTRN:
    case IR::IROps::OP_VTRN2:
    case IR::IROps::OP_VREV32:
    case IR::IROps::OP_VREV64:
    case IR::IROps::OP_VEXTR:
    case IR::IROps::OP_WASMVPSHUFB:
    case IR::IROps::OP_VTBL1:
    case IR::IROps::OP_VTBL2:
    case IR::IROps::OP_VTBX1:
    case IR::IROps::OP_CRC32:
    case IR::IROps::OP_POPCOUNT:
    case IR::IROps::OP_FINDLSB:
    case IR::IROps::OP_FINDMSB:
    case IR::IROps::OP_REV:
    case IR::IROps::OP_PARITY:
    case IR::IROps::OP_EXTR:
    case IR::IROps::OP_MULH:
    case IR::IROps::OP_UMULH:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
      break;
    default:
      return std::nullopt;
    }
    ++Idx;
  }
  // Keep H1-w296 RMW paired loads strictly on their existing verified path:
  // reject only when a WasmLoadMemTSO shares the exact same (Addr, Offset) as the store.
  if (Info.StoreCount > 0 && SawWasmLoadTSO) {
    for (size_t Si = 0; Si < Info.StoreCount; ++Si) {
      const size_t SIdx = StoreIdxs[Si];
      const auto* St = (Ops[SIdx].second->Op == IR::IROps::OP_STOREMEM)
        ? IR.GetOp<IR::IROp_StoreMem>(Ops[SIdx].first)
        : nullptr;
      const auto* StTSO = (Ops[SIdx].second->Op == IR::IROps::OP_STOREMEMTSO)
        ? IR.GetOp<IR::IROp_StoreMemTSO>(Ops[SIdx].first)
        : nullptr;
      const auto StAddr = St ? St->Addr : (StTSO ? StTSO->Addr : IR::OrderedNodeWrapper {});
      const auto StOff = St ? St->Offset : (StTSO ? StTSO->Offset : IR::OrderedNodeWrapper {});
      for (size_t K = Info.LoadIdx; K < SIdx; ++K) {
        if (Ops[K].second->Op == IR::IROps::OP_WASMLOADMEMTSO) {
          const auto* Ld = IR.GetOp<IR::IROp_WasmLoadMemTSO>(Ops[K].first);
          if (Ld->Addr == StAddr && Ld->Offset == StOff) {
            return std::nullopt;
          }
        }
      }
    }
  }
  // For 2+-memop blocks, prove idempotent retry from LoadIdx using exact
  // live-in tracking: an op in [LoadIdx .. LastMemIdx) may overwrite Dest
  // if Dest was already defined inside [LoadIdx .. K) (e.g. LoadIdx loads xmm0,
  // followed by in-place pand/psubw/pshufb xmm0, xmm1, then store xmm0), since
  // retrying from LoadIdx recomputes Dest. Reject only overwrites of registers
  // read before being defined inside [LoadIdx .. LastMemIdx).
  // H2-w318/W322: If that fails solely because Store->Addr reuses Load->Addr's
  // temp GPR (e.g. Python _json copy loops 0x341b/0x3444/0x55d4/0x6163), back up
  // Info.LoadIdx over up to 4 pure register-only address-calculation ops
  // strictly inside the same guest instruction (no flag/context/memory ops).
  if (Info.LoadCount >= 2) {
    auto CheckIdempotentFrom = [&](size_t StartIdx) -> bool {
      bool LiveInOverflow = false;
      uint64_t LiveInCount = 0;
      std::array<uint32_t, 32> LiveInRaws {};
      uint64_t DefinedCount = 0;
      std::array<uint32_t, 32> DefinedRaws {};
      auto IsDefined = [&](uint32_t Raw) -> bool {
        for (uint64_t i = 0; i < DefinedCount; ++i) {
          if (DefinedRaws[i] == Raw) return true;
        }
        return false;
      };
      auto AddDefined = [&](uint32_t Raw) {
        if (IsDefined(Raw)) return;
        if (DefinedCount < DefinedRaws.size()) {
          DefinedRaws[DefinedCount++] = Raw;
        }
      };
      auto AddLiveInRead = [&](uint32_t Raw) {
        if (IsDefined(Raw)) return;
        for (uint64_t i = 0; i < LiveInCount; ++i) {
          if (LiveInRaws[i] == Raw) return;
        }
        if (LiveInCount < LiveInRaws.size()) {
          LiveInRaws[LiveInCount++] = Raw;
        } else {
          LiveInOverflow = true;
        }
      };
      auto IsLiveInRead = [&](uint32_t Raw) -> bool {
        if (LiveInOverflow) return true;
        for (uint64_t i = 0; i < LiveInCount; ++i) {
          if (LiveInRaws[i] == Raw) return true;
        }
        return false;
      };
      for (size_t K = StartIdx; K < Info.LastMemIdx; ++K) {
        const auto [Node, Header] = Ops[K];
        const uint8_t NumArgs = IR::GetRAArgs(Header->Op);
        for (uint8_t A = 0; A < NumArgs; ++A) {
          const auto Arg = Header->Args[A];
          if (Arg.IsInvalid()) continue;
          const IR::PhysicalRegister R = Arg.IsImmediate()
            ? IR::PhysicalRegister(Arg)
            : IR::PhysicalRegister(IR.GetNode(Arg));
          AddLiveInRead(R.Raw);
        }
        if (Header->Op == IR::IROps::OP_STORENZCV || Header->Op == IR::IROps::OP_STOREPF ||
            Header->Op == IR::IROps::OP_STOREAF || Header->Op == IR::IROps::OP_STORECONTEXT) {
          return false; // keep flag/context writes outside [StartIdx .. LastMemIdx)
        }
        if (IR::GetHasDest(Header->Op) || Header->Op == IR::IROps::OP_STOREREGISTER) {
          const IR::PhysicalRegister Dest(Node);
          if (IsLiveInRead(Dest.Raw)) {
            return false;
          }
          AddDefined(Dest.Raw);
        }
      }
      return true;
    };
    if (!CheckIdempotentFrom(Info.LoadIdx)) {
      auto IsPureAddrCalcOp = [](IR::IROps Op) noexcept -> bool {
        switch (Op) {
        case IR::IROps::OP_ADD:
        case IR::IROps::OP_SUB:
        case IR::IROps::OP_LSHL:
        case IR::IROps::OP_ADDSHIFT:
        case IR::IROps::OP_WASMADDRSCALEADD:
        case IR::IROps::OP_COPY:
        case IR::IROps::OP_CONSTANT:
        case IR::IROps::OP_INLINECONSTANT:
          return true;
        default:
          return false;
        }
      };
      bool Matched = false;
      size_t Cand = Info.LoadIdx;
      for (size_t Step = 0; Step < 4 && Cand > 0 && IsPureAddrCalcOp(Ops[Cand - 1].second->Op); ++Step) {
        --Cand;
        if (CheckIdempotentFrom(Cand)) {
          Info.LoadIdx = Cand;
          Matched = true;
          break;
        }
      }
      if (!Matched) {
        return std::nullopt;
      }
    }
  }
  return Info;
}

std::optional<ColdRetTailPlan> MatchColdRetTail(const IR::IRListView& IR, IR::Ref BlockNode) {
  const auto* BlockHeader = IR.GetOp<IR::IROp_CodeBlock>(BlockNode);
  if (!BlockHeader) {
    return std::nullopt;
  }
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  for (auto [Node, Header] : IR.GetCode(BlockNode)) {
    Ops.push_back({Node, Header});
  }
  ssize_t ExitIdx = static_cast<ssize_t>(Ops.size()) - 1;
  while (ExitIdx >= 0 && Ops[static_cast<size_t>(ExitIdx)].second->Op == IR::IROps::OP_ENDBLOCK) {
    --ExitIdx;
  }
  if (ExitIdx < 1 || Ops[static_cast<size_t>(ExitIdx)].second->Op != IR::IROps::OP_EXITFUNCTION) {
    return std::nullopt;
  }
  const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(Ops[static_cast<size_t>(ExitIdx)].first);
  if (Exit->Hint != IR::BranchHint::Return || !Exit->CallReturnAddress.IsInvalid() ||
      !Exit->CallReturnBlock.IsInvalid() || Exit->PatchSiteAddress != 0 || Exit->PatchSiteSize != 0 ||
      Exit->NewRIP.IsInvalid()) {
    return std::nullopt;
  }
  ssize_t PopIdx = ExitIdx - 1;
  while (PopIdx >= 0 && Ops[static_cast<size_t>(PopIdx)].second->Op == IR::IROps::OP_GUESTOPCODE) {
    --PopIdx;
  }
  if (PopIdx < 0 || Ops[static_cast<size_t>(PopIdx)].second->Op != IR::IROps::OP_POP) {
    return std::nullopt;
  }
  const auto* PopHeader = Ops[static_cast<size_t>(PopIdx)].second;
  if (PopHeader->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }
  const auto* Pop = IR.GetOp<IR::IROp_Pop>(Ops[static_cast<size_t>(PopIdx)].first);
  if (Pop->InoutAddr.IsInvalid() || Pop->OutValue.IsInvalid()) {
    return std::nullopt;
  }
  auto PhysRegOf = [&](IR::OrderedNodeWrapper W) -> IR::PhysicalRegister {
    return W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
  };
  const IR::PhysicalRegister AddrReg = PhysRegOf(Pop->InoutAddr);
  const IR::PhysicalRegister OutReg = PhysRegOf(Pop->OutValue);
  const IR::PhysicalRegister RipReg = PhysRegOf(Exit->NewRIP);
  if (AddrReg.AsRegClass() != IR::RegClass::GPRFixed || AddrReg.Reg != FEXCore::X86State::REG_RSP) {
    return std::nullopt;
  }
  if (OutReg.Raw != RipReg.Raw) {
    return std::nullopt;
  }
  return ColdRetTailPlan {
    .LoadIdx = static_cast<size_t>(PopIdx),
    .AddIdx = static_cast<size_t>(PopIdx),
    .ExitIdx = static_cast<size_t>(ExitIdx),
  };
}

WasmCompiledInternalHelper BuildColdRetHelper(uint32_t Load64FuncIdx, bool SinkSnapshotLocation,
                                              bool SnapshotMode, bool ExactInsnBudgetMode,
                                              std::optional<uint32_t> TailProbeFuncIdx,
                                              std::optional<uint32_t> ResolveTailImport,
                                              std::optional<uint32_t> TailBlockType,
                                              bool UseMem32Table32) {
  // (param 0: i64 frame, param 1: i64 faultRip, param 2: i64 flagsAndBudget) -> (result i64)
  // flagsAndBudget: bits 0..31 = budgetDelta, bit 32 = normalizeCarry, bits 33..47 = completed.
  CodeEmitter::FunctionType Type {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
    {CodeEmitter::ValType::I64}};
  fextl::vector<CodeEmitter::ValType> Locals = {
    CodeEmitter::ValType::I64, // 3: rsp
    CodeEmitter::ValType::I64, // 4: poppedRip
    CodeEmitter::ValType::I32, // 5: fault
    CodeEmitter::ValType::I64, // 6: cachePtr / slot
    CodeEmitter::ValType::I64, // 7: seqTag / completed
  };
  CodeEmitter::FunctionEmitter Fn {
    Type.Params,
    std::move(Locals),
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                    : CodeEmitter::FunctionEmitter::LocalLayout::Declared};
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
    Fn.EnableCachedI32Param(0);
  }
  constexpr uint32_t Frame = 0;
  constexpr uint32_t FaultRip = 1;
  constexpr uint32_t FlagsAndBudget = 2;
  constexpr uint32_t Rsp = 3;
  constexpr uint32_t PoppedRip = 4;
  constexpr uint32_t Fault = 5;
  constexpr uint32_t CachePtr = 6;
  constexpr uint32_t SeqTag = 7;

  constexpr uint32_t RspOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RSP]);
  constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
  constexpr uint32_t NzcvOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
  constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
  constexpr uint32_t PageCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterEC);
  constexpr uint32_t SeqReadTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterECFillSRA);

  Fn.LocalGet(Frame);
  Require(Fn.I64Load(RspOffset, 3), "Wasm64 ColdRet load rsp");
  Fn.LocalSet(Rsp);

  Fn.LocalGet(Frame);
  Require(Fn.I64Load(PageCachePtrOffset), "Wasm64 ColdRet load PageCache");
  Fn.LocalSet(CachePtr);

  Fn.LocalGet(Frame);
  Require(Fn.I64Load(SeqReadTagOffset), "Wasm64 ColdRet load SeqReadTag");
  Fn.LocalSet(SeqTag);

#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (SnapshotMode && !SinkSnapshotLocation) {
    Fn.LocalGet(Frame);
    Fn.LocalGet(FaultRip);
    Require(Fn.I64Store(SnapshotAccessPC), "Wasm64 ColdRet store AccessPC");
    Fn.LocalGet(Frame);
    Fn.LocalGet(FlagsAndBudget);
    Fn.I64Const(33);
    Fn.I64ShrU();
    Require(Fn.I64Store(SnapshotCompleted), "Wasm64 ColdRet store Completed");
  }
#else
  (void)SnapshotMode;
#endif

  Fn.LocalGet(Rsp);
  Fn.LocalGet(Frame);
  Fn.LocalGet(CachePtr);
  Fn.LocalGet(SeqTag);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (SinkSnapshotLocation) {
    Fn.LocalGet(FaultRip);
    Fn.LocalGet(FlagsAndBudget);
    Fn.I64Const(33);
    Fn.I64ShrU();
  }
#else
  (void)SinkSnapshotLocation;
#endif
  Fn.Call(Load64FuncIdx);
  Fn.LocalSet(Fault);
  Fn.LocalSet(PoppedRip);

  Fn.LocalGet(Fault);
  Fn.IfUnlikely();
    Fn.LocalGet(FlagsAndBudget);
    Fn.I64Const(32);
    Fn.I64ShrU();
    Fn.I64Const(1);
    Fn.I64And();
    Fn.I32WrapI64();
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.LocalGet(Frame);
      Require(Fn.I32Load(NzcvOffset), "Wasm64 ColdRet load nzcv");
      Fn.I32Const(1 << 29);
      Fn.I32Xor();
      Require(Fn.I32Store(NzcvOffset), "Wasm64 ColdRet flip CF");
    Fn.End();
    Fn.LocalGet(Frame);
    Fn.LocalGet(FaultRip);
    Require(Fn.I64Store(RipOffset, 3), "Wasm64 ColdRet store fault rip");
#if defined(WAFEX_SNAPSHOT_COMPILER)
    Fn.I64Const(SnapshotMode ? static_cast<int64_t>(SnapshotTranslationMiss)
                             : static_cast<int64_t>(WasmExitReason::GuestFault));
#else
    Fn.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
#endif
    Fn.Return();
  Fn.End();

  Fn.LocalGet(Frame);
  Fn.LocalGet(Rsp);
  Fn.I64Const(8);
  Fn.I64Add();
  Require(Fn.I64Store(RspOffset, 3), "Wasm64 ColdRet store rsp+8");

  if (ExactInsnBudgetMode) {
    Fn.LocalGet(FlagsAndBudget);
    Fn.I32WrapI64();
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.LocalGet(Frame);
      Require(Fn.I32Load(BudgetOffset), "Wasm64 ColdRet load budget");
      Fn.LocalGet(FlagsAndBudget);
      Fn.I32WrapI64();
      Fn.I32Sub();
      Require(Fn.I32Store(BudgetOffset), "Wasm64 ColdRet store budget");
    Fn.End();
  }

  Fn.LocalGet(Frame);
  Fn.LocalGet(PoppedRip);
  Require(Fn.I64Store(RipOffset, 3), "Wasm64 ColdRet store popped rip");

  if (ResolveTailImport.has_value() && TailBlockType.has_value()) {
    if (TailProbeFuncIdx.has_value()) {
      Fn.LocalGet(Frame);
      Fn.LocalGet(PoppedRip);
      Fn.Call(*TailProbeFuncIdx);
      if (UseMem32Table32) {
        // Reconcile H2-w292 with H1-w298: w32 TailProbeHelper returns i32 slot directly.
        Fn.LocalTee(Fault);
        Fn.If();
          Fn.LocalGet(Frame);
          Fn.LocalGet(Fault);
          Fn.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I64,
              CodeEmitter::MemoryAddressWidth::I32});
          Fn.ReturnCallIndirect(*TailBlockType);
          Fn.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        Fn.End();
      } else {
        Fn.LocalTee(CachePtr);
        Fn.I64Eqz();
        Fn.I32Eqz();
        Fn.If();
          Fn.LocalGet(Frame);
          Fn.LocalGet(CachePtr);
          Fn.ReturnCallIndirect(*TailBlockType);
        Fn.End();
      }
    } else {
      Fn.LocalGet(Frame);
      Fn.Call(*ResolveTailImport);
      Fn.LocalTee(CachePtr);
      Fn.I64Eqz();
      Fn.I32Eqz();
      Fn.If();
        Fn.LocalGet(Frame);
        Fn.LocalGet(CachePtr);
        Fn.ReturnCallIndirect(*TailBlockType);
      Fn.End();
    }
  }
  Fn.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Fn.Return();

  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildTailProbeHelper(uint32_t ResolveImport, bool CheckCsIdx,
                                                bool Pure64Bit, bool UseMem32Table32) {
  // (param 0: i64 frame, param 1: i64 newRip) -> (result tableSlot: i32 on table32, i64 on table64; 0 = miss)
  CodeEmitter::FunctionType Type {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
    {UseMem32Table32 ? CodeEmitter::ValType::I32 : CodeEmitter::ValType::I64}};
  fextl::vector<CodeEmitter::ValType> Locals = {
    CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
    CodeEmitter::ValType::I64}; // CachedEp64
  if (UseMem32Table32) {
    Locals.push_back(CodeEmitter::ValType::I32); // EntryPtr32
  }
  CodeEmitter::FunctionEmitter Fn {
    Type.Params,
    std::move(Locals),
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse
                    : CodeEmitter::FunctionEmitter::LocalLayout::Declared};
  constexpr uint32_t Frame = 0, NewRIP = 1;
  constexpr uint32_t CachePtr = 2, EntryPtr = 3, Slot = 4, CachedEp64 = 5, EntryPtr32 = 6;
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
    // H1-w293: Cache immutable Frame ctx32 once in w32 TailProbeHelper.
    Fn.EnableCachedI32Param(Frame);
  }
  constexpr uint32_t TailCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.L2Pointer);
  constexpr uint32_t GlobalTailEpochPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite);
  constexpr uint32_t CompatTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadPauseHandlerSpillSRA);
  constexpr uint32_t ExpectedCsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopFillSRA);
  constexpr uint32_t CsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);
  constexpr uint32_t Entries = offsetof(WasmTailCache, Entries);

  Require(Fn.Block(), "Wasm64 TailProbeHelper could not open miss block");
  Fn.LocalGet(Frame);
  Require(Fn.I64Load(TailCachePtrOffset), "Wasm64 TailProbeHelper load TailCache ptr");
  Fn.LocalTee(CachePtr);
  Fn.I64Eqz();
  Require(Fn.BrIfUnlikely(0), "Wasm64 TailProbeHelper null TailCache ptr");

  if (CheckCsIdx) {
    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(CsIdxOffset), "Wasm64 TailProbeHelper load cs_idx");
    Fn.LocalGet(Frame);
    Require(Fn.I32Load(ExpectedCsIdxOffset), "Wasm64 TailProbeHelper load expected cs_idx");
    Fn.I32Ne();
    Require(Fn.BrIfUnlikely(0), "Wasm64 TailProbeHelper cs_idx mismatch");
  }

  if (!Pure64Bit) {
    Fn.LocalGet(NewRIP);
    Fn.LocalGet(Frame);
    Require(Fn.I64Load(CompatTagOffset), "Wasm64 TailProbeHelper load compat32 tag");
    Fn.I64Or();
    Fn.LocalSet(NewRIP);
  }
  EmitTailCacheSetByteOffset(Fn, NewRIP);
  Fn.LocalGet(CachePtr);
  Fn.I64Add();
  if (UseMem32Table32) {
    // H1-w293: Wrap bucket EntryPtr once into EntryPtr32 (4 -> 1 wraps).
    Fn.I32WrapI64();
    Fn.LocalSet(EntryPtr32);
  } else {
    Fn.LocalSet(EntryPtr);
  }

  // C3-w113 (reconciled on H1-w293): load MonoBackpatcherWrite (1920) & epoch word ONCE for Way 0/1.
  Fn.LocalGet(Frame);
  Require(Fn.I64Load(GlobalTailEpochPtrOffset), "Wasm64 TailProbeHelper load epoch ptr");
  Fn.LocalTee(CachedEp64);
  Fn.I64Eqz();
  Require(Fn.BrIfUnlikely(0), "Wasm64 TailProbeHelper null epoch ptr");
  Fn.LocalGet(CachedEp64);
  Require(Fn.I64Load(0), "Wasm64 TailProbeHelper load epoch word");
  Fn.LocalTee(CachedEp64);
  Fn.I64Eqz();
  Require(Fn.BrIfUnlikely(0), "Wasm64 TailProbeHelper zero epoch word");

  EmitTailCacheTwoWayProbe(Fn, Frame, UseMem32Table32 ? EntryPtr32 : EntryPtr, NewRIP, Slot, Entries,
                           std::nullopt, [&]() {
    Fn.LocalGet(Slot);
    Fn.I32WrapI64();
    if (!UseMem32Table32) {
      Fn.I64ExtendI32U();
    }
    Fn.Return();
  }, CachedEp64, UseMem32Table32);
  Fn.End();

  Fn.LocalGet(Frame);
  Fn.Call(ResolveImport);
  if (UseMem32Table32) {
    Fn.I32WrapI64();
  }
  auto Body = Fn.FinishAndTake();
  return WasmCompiledInternalHelper {
    std::move(Type),
    std::move(Body),
    Fn.TakeBranchHints()};
}

const WasmCompiledInternalHelper& GetCachedTailProbeHelper(uint32_t ResolveImport, bool CheckCsIdx,
                                                           bool Pure64Bit, bool UseMem32Table32) {
  const uint32_t Key = (ResolveImport << 3) |
                       (CheckCsIdx ? 4u : 0u) |
                       (Pure64Bit ? 2u : 0u) |
                       (UseMem32Table32 ? 1u : 0u);
  thread_local fextl::vector<std::pair<uint32_t, WasmCompiledInternalHelper>> Cache;
  for (const auto& [K, H] : Cache) {
    if (K == Key) {
      return H;
    }
  }
  auto Built = BuildTailProbeHelper(ResolveImport, CheckCsIdx, Pure64Bit, UseMem32Table32);
  if (Cache.size() >= 32u) {
    Cache.clear();
  }
  Cache.emplace_back(Key, std::move(Built));
  return Cache.back().second;
}

const WasmCompiledInternalHelper& GetCachedColdRetHelper(uint32_t Load64FuncIdx, bool SinkSnapshotLocation,
                                                         bool SnapshotMode, bool ExactInsnBudgetMode,
                                                         std::optional<uint32_t> TailProbeFuncIdx,
                                                         std::optional<uint32_t> ResolveTailImport,
                                                         std::optional<uint32_t> TailBlockType,
                                                         bool UseMem32Table32) {
  struct ColdRetCacheKey {
    uint32_t Load64FuncIdx;
    uint32_t Flags;
    std::optional<uint32_t> TailProbeFuncIdx;
    std::optional<uint32_t> ResolveTailImport;
    std::optional<uint32_t> TailBlockType;
    bool operator==(const ColdRetCacheKey& O) const noexcept {
      return Load64FuncIdx == O.Load64FuncIdx &&
             Flags == O.Flags &&
             TailProbeFuncIdx == O.TailProbeFuncIdx &&
             ResolveTailImport == O.ResolveTailImport &&
             TailBlockType == O.TailBlockType;
    }
  };
  const ColdRetCacheKey Key {
    Load64FuncIdx,
    (SinkSnapshotLocation ? 1u : 0u) |
        (SnapshotMode ? 2u : 0u) |
        (ExactInsnBudgetMode ? 4u : 0u) |
        (UseMem32Table32 ? 8u : 0u),
    TailProbeFuncIdx,
    ResolveTailImport,
    TailBlockType,
  };
  thread_local fextl::vector<std::pair<ColdRetCacheKey, WasmCompiledInternalHelper>> Cache;
  for (const auto& [K, H] : Cache) {
    if (K == Key) {
      return H;
    }
  }
  auto Built = BuildColdRetHelper(Load64FuncIdx, SinkSnapshotLocation, SnapshotMode,
                                  ExactInsnBudgetMode, TailProbeFuncIdx, ResolveTailImport,
                                  TailBlockType, UseMem32Table32);
  if (Cache.size() >= 64u) {
    Cache.clear();
  }
  Cache.emplace_back(Key, std::move(Built));
  return Cache.back().second;
}

// H1-w301: per-kind bitmask (bits 0..9 = Load8..Store128) for selective local
// FastMem inlining in multi-kind blocks (zero IRCompiler.h edits).
thread_local uint32_t ActiveSelectiveLocalFastMemMask = 0;
uint32_t GetSelectiveLocalFastMemMask() {
  return ActiveSelectiveLocalFastMemMask;
}

namespace {
struct SharedConstMICTargets {
  const fextl::vector<uint64_t>* DistinctConstRIPs = nullptr;
  bool HasDynamicExit = false;
};
thread_local const SharedConstMICTargets* ActiveSharedConstMICTargets = nullptr;
struct ScopedSelectiveLocalFastMemMask {
  uint32_t Prev;
  explicit ScopedSelectiveLocalFastMemMask(uint32_t Next) : Prev(ActiveSelectiveLocalFastMemMask) {
    ActiveSelectiveLocalFastMemMask = Next;
  }
  ~ScopedSelectiveLocalFastMemMask() {
    ActiveSelectiveLocalFastMemMask = Prev;
  }
};
// C3-w187: True when the compiled module has <= 1 dynamic OP_EXITFUNCTION(Return),
// enabling 4-way private MIC (12/24 globals) for single-ret leaves (e.g. qsort_cmp_u32)
// while keeping 2-way on multi-exit blocks (py_json / py_re).
thread_local bool ActiveSingleReturnExitModule = false;

struct ScopedSingleReturnExitModule {
  bool Prev;
  explicit ScopedSingleReturnExitModule(bool Next) noexcept
    : Prev(ActiveSingleReturnExitModule) {
    ActiveSingleReturnExitModule = Next;
  }
  ~ScopedSingleReturnExitModule() {
    ActiveSingleReturnExitModule = Prev;
  }
};

struct ScopedSharedConstMICTargets {
  const SharedConstMICTargets* Prev;
  explicit ScopedSharedConstMICTargets(const SharedConstMICTargets* Next) noexcept
    : Prev(ActiveSharedConstMICTargets) {
    ActiveSharedConstMICTargets = Next;
  }
  ~ScopedSharedConstMICTargets() {
    ActiveSharedConstMICTargets = Prev;
  }
};
} // namespace

void EmitTailExitSequence(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask,
                          const WasmSystemImports* SystemImports, WasmImportTracker* ImportTracker,
                          bool CheckCsIdx, bool Is64BitGuest, std::optional<uint64_t> ConstNewRIP,
                          uint64_t GuestEntry, fextl::vector<size_t>* SelfReturnCallRelocs,
                          bool HasLocalBudget, bool HasDeferredSyscallR11, WasmFastMemTracker* FastMem,
                          bool IsReturnExit, fextl::vector<size_t>* TailProbeRelocs,
                          WasmPrivateGlobalMICTracker* PrivateGlobalMIC,
                          bool IsIndirectCallExit) {
  if (HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, FastMem);
  }
  EmitMaterializeGuestRegisters(Function, Mask);
  if (HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  if (SystemImports && SystemImports->ResolveTailTarget && SystemImports->TailBlockType) {
    const bool Pure64Bit = Is64BitGuest && !CheckCsIdx;
    const std::optional<uint32_t> DirectModuleTarget =
      (Pure64Bit && ConstNewRIP && SystemImports) ? SystemImports->FindDirectModuleTarget(*ConstNewRIP) : std::nullopt;
    if (Pure64Bit && SystemImports->OmitDirectModuleEpochCheck) {
      if (ConstNewRIP) {
        if (*ConstNewRIP == GuestEntry && SelfReturnCallRelocs != nullptr) {
          Function.LocalGet(WasmStateParameter);
          SelfReturnCallRelocs->push_back(Function.CallPlaceholder(/*Tail=*/true));
          return;
        }
        if (DirectModuleTarget.has_value()) {
          Function.LocalGet(WasmStateParameter);
          Function.ReturnCall(*DirectModuleTarget);
          return;
        }
      } else {
        const auto DirectDynamicTargets =
          IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
        if (!DirectDynamicTargets.empty()) {
          EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
        }
      }
    }

    constexpr uint32_t TailCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.L2Pointer);
    constexpr uint32_t GlobalTailEpochPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite);
    constexpr uint32_t CompatTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadPauseHandlerSpillSRA);
    constexpr uint32_t ExpectedCsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopFillSRA);
    constexpr uint32_t CsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);
    constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    constexpr uint32_t CurEpLocal = WasmForeignGenerationLocal;
    constexpr uint32_t SlotTmpLocal = WasmArithmeticResultLocal;

    auto EmitReturnCallIndirectI32Slot = [&]() {
      Function.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I64,
          CodeEmitter::MemoryAddressWidth::I32});
      Function.ReturnCallIndirect(*SystemImports->TailBlockType);
      Function.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I32});
    };

    // C3-w180: Optional Way1Base turns dynamic return MIC into a 2-way private (key, slot, epoch) cache.
    auto EmitMicGuardAndRefillOnResolverHit = [&](uint32_t BaseGlobal, bool IsConst, bool SlotIsI32 = false,
                                                  std::optional<uint32_t> Way1Base = std::nullopt,
                                                  std::optional<uint32_t> Way2Base = std::nullopt,
                                                  std::optional<uint32_t> Way3Base = std::nullopt) {
      Require(Function.Block(), "Wasm64 could not open MIC resolver refill block");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache ptr for MIC refill");
      Function.LocalTee(WasmScratchLocal2);
      Function.I64Eqz();
      Require(Function.BrIf(0), "Wasm64 could not skip MIC refill on null TailCache ptr");
      if (CheckCsIdx) {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I32Load16U(CsIdxOffset), "Wasm64 could not load cs_idx for MIC refill");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I32Load(ExpectedCsIdxOffset), "Wasm64 could not load expected cs_idx for MIC refill");
        Function.I32Ne();
        Require(Function.BrIf(0), "Wasm64 could not skip MIC refill on cs_idx mismatch");
      }
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for MIC refill");
      Function.LocalTee(SlotTmpLocal);
      Function.I64Eqz();
      Require(Function.BrIf(0), "Wasm64 could not skip MIC refill on null epoch ptr");
      Function.LocalGet(SlotTmpLocal);
      Require(Function.I64Load(0), "Wasm64 could not load epoch for MIC refill");
      Function.LocalTee(CurEpLocal);
      // C3-w114: Reject any epoch with (uint32_t)ep == 0 (incl. 0 and cold sentinel 1<<32).
      Function.I32WrapI64();
      Function.I32Eqz();
      Require(Function.BrIf(0), "Wasm64 could not skip MIC refill on zero low-32 epoch");
      Function.LocalGet(WasmScratchLocal2);
      Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load LocalEpoch for MIC refill");
      Function.LocalGet(CurEpLocal);
      Function.I64Ne();
      Require(Function.BrIf(0), "Wasm64 could not skip MIC refill on epoch mismatch");
      if (IsConst) {
        if (SlotIsI32) {
          Function.LocalGet(WasmNZCVLocal);
          Function.I64ExtendI32U();
        } else {
          Function.LocalGet(WasmScratchLocal0);
        }
        Function.GlobalSet(BaseGlobal);
        Function.LocalGet(CurEpLocal);
        Function.GlobalSet(BaseGlobal + 1u);
      } else {
        if (Pure64Bit) {
          Function.LocalGet(WasmScratchLocal1);
        } else {
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP for MIC refill");
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(CompatTagOffset), "Wasm64 could not load compat32 tag for MIC refill");
          Function.I64Or();
        }
        if (Way1Base.has_value()) {
          // Shift old way0 -> way1 when NewKey != way0.key (SlotTmpLocal is dead after epoch load).
          Function.LocalTee(SlotTmpLocal);
          Function.GlobalGet(BaseGlobal);
          Function.I64Ne();
          Function.If();
          if (Way2Base.has_value() && Way3Base.has_value()) {
            // C3-w187: Shift way2 -> way3, way1 -> way2 before way0 -> way1.
            Function.GlobalGet(*Way2Base);
            Function.GlobalSet(*Way3Base);
            Function.GlobalGet(*Way2Base + 1u);
            Function.GlobalSet(*Way3Base + 1u);
            Function.GlobalGet(*Way2Base + 2u);
            Function.GlobalSet(*Way3Base + 2u);
            Function.GlobalGet(*Way1Base);
            Function.GlobalSet(*Way2Base);
            Function.GlobalGet(*Way1Base + 1u);
            Function.GlobalSet(*Way2Base + 1u);
            Function.GlobalGet(*Way1Base + 2u);
            Function.GlobalSet(*Way2Base + 2u);
          }
          Function.GlobalGet(BaseGlobal);
          Function.GlobalSet(*Way1Base);
          Function.GlobalGet(BaseGlobal + 1u);
          Function.GlobalSet(*Way1Base + 1u);
          Function.GlobalGet(BaseGlobal + 2u);
          Function.GlobalSet(*Way1Base + 2u);
          Function.End();
          Function.LocalGet(SlotTmpLocal);
        }
        Function.GlobalSet(BaseGlobal);
        if (SlotIsI32) {
          Function.LocalGet(WasmNZCVLocal);
          Function.I64ExtendI32U();
        } else {
          Function.LocalGet(WasmScratchLocal0);
        }
        Function.GlobalSet(BaseGlobal + 1u);
        Function.LocalGet(CurEpLocal);
        Function.GlobalSet(BaseGlobal + 2u);
      }
      Function.End();
    };

    if (TailProbeRelocs != nullptr && !ConstNewRIP && Pure64Bit &&
        PrivateGlobalMIC != nullptr && ActiveSharedConstMICTargets != nullptr &&
        ActiveSharedConstMICTargets->DistinctConstRIPs != nullptr &&
        !ActiveSharedConstMICTargets->DistinctConstRIPs->empty() &&
        (SystemImports->OmitDirectModuleEpochCheck ||
         (IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets).empty())) {
      const auto& ConstRIPs = *ActiveSharedConstMICTargets->DistinctConstRIPs;
      const bool HasDyn = ActiveSharedConstMICTargets->HasDynamicExit;
      // C3-w106: Eliminate shared-MIC thrashing across multi-const and mixed C+D hoisted blocks
      // while keeping dirty-register flush, budget check, and TailProbeHelper shared once.
      // Per-distinct ConstRIP allocation (2 globals each on Pure64Bit) hits 0/60 MaxGlobals=24 cap.
      const bool PureConstFits =
        !HasDyn && ConstRIPs.size() <= 16u &&
        (PrivateGlobalMIC->Allocated + ConstRIPs.size() * 2u <= WasmPrivateGlobalMICTracker::MaxGlobals);
      const bool NeedDynFallback = !PureConstFits;
      const uint32_t MinNeededGlobals = (NeedDynFallback ? 3u : 0u) + 2u;
      std::optional<uint32_t> FallbackDynMicBase;
      if (NeedDynFallback &&
          (PrivateGlobalMIC->Allocated + MinNeededGlobals <= WasmPrivateGlobalMICTracker::MaxGlobals)) {
        FallbackDynMicBase = PrivateGlobalMIC->Allocate(3u);
      }
      struct ConstMicSlot {
        uint64_t RIP;
        uint32_t BaseGlobal;
      };
      constexpr size_t MaxMixedConstSites = 14u;
      constexpr size_t MaxConstSlotCap = 16u;
      const size_t MaxConstSites = PureConstFits ? MaxConstSlotCap : MaxMixedConstSites;
      // Z2 W554: Stack array eliminates TLS lookup + vector clear/push_back overhead (cap <= 16).
      std::array<ConstMicSlot, MaxConstSlotCap> ConstMicSlots {};
      size_t NumConstMicSlots = 0u;
      if (PrivateGlobalMIC->Allocated + 2u <= WasmPrivateGlobalMICTracker::MaxGlobals &&
          (!NeedDynFallback || FallbackDynMicBase.has_value()))
      for (uint64_t TargetRIP : ConstRIPs) {
        if (NumConstMicSlots >= MaxConstSites) {
          break;
        }
        const std::optional<uint32_t> Base = PrivateGlobalMIC->Allocate(2u);
        if (!Base.has_value()) {
          break;
        }
        ConstMicSlots[NumConstMicSlots++] = ConstMicSlot {TargetRIP, *Base};
      }
      if (NumConstMicSlots != 0u) {
        Require(Function.Block(), "Wasm64 could not open multi-const MIC miss block");
        // Reuse C3-w103 invariant: frame[1920] != 0 implies bound frame (skip L2Pointer load on hit).
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for multi-const MIC");
        Function.LocalTee(CurEpLocal);
        Function.I64Eqz();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null epoch ptr for multi-const MIC");
        Function.LocalGet(CurEpLocal);
        Require(Function.I64Load(0), "Wasm64 could not load epoch for multi-const MIC");
        // C3-w114: Cold sentinel 1<<32 (low-32 == 0) never matches valid epochs; drop hot ep==0 check.
        Function.LocalSet(CurEpLocal);
        // C3-w191: Coalesce >= 2 multi-const (+ fallback dyn) MIC hit arms into one
        // shared ReturnCallIndirect via a typed i64 $Hit block (cuts py_re_6448ab rci
        // 12 -> 2 and eliminates duplicate state-get / [i32.wrap_i64] / tail-call tails).
        const bool CoalesceHitTail =
          (NumConstMicSlots + (FallbackDynMicBase.has_value() ? 1u : 0u)) >= 2u;
        if (CoalesceHitTail) {
          Function.LocalGet(WasmStateParameter);
          Require(Function.Block(CodeEmitter::ValType::I64), "Wasm64 could not open multi-const MIC hit block");
        }
        // H1-w310: Check FallbackDynMicBase BEFORE ConstMicSlots when a block mixes
        // const exits with a dynamic indirect call (e.g. libc msort_with_tmp / qsort
        // `call *%rax` comparator). Refill only writes FallbackDynMicBase when NewRIP
        // matched no ConstMicSlot, so matching RIP with stale epoch can br to miss
        // straight to TailProbeHelper without scanning any ConstMicSlot.
        if (FallbackDynMicBase.has_value()) {
          Function.LocalGet(WasmScratchLocal1);
          Function.GlobalGet(*FallbackDynMicBase);
          Function.I64Eq();
          Require(Function.If(), "Wasm64 could not open fallback dyn MIC RIP match");
          Function.LocalGet(CurEpLocal);
          Function.GlobalGet(*FallbackDynMicBase + 2u);
          Function.I64Eq();
          Require(Function.IfLikely(), "Wasm64 could not open fallback dyn MIC hit branch");
          if (CoalesceHitTail) {
            Function.GlobalGet(*FallbackDynMicBase + 1u);
            Require(Function.Br(2), "Wasm64 could not branch to shared dyn MIC hit");
          } else {
            Function.LocalGet(WasmStateParameter);
            Function.GlobalGet(*FallbackDynMicBase + 1u);
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          }
          Function.End();
          Require(Function.Br(CoalesceHitTail ? 2u : 1u), "Wasm64 could not branch to miss after stale dyn MIC");
          Function.End();
        }
        // C3-w215: Compute (NewRIP - BaseRIP) once into WasmScratchLocal0 when
        // delta-encoded SLEB128 compares strictly save bytes (bijective mod 2^64;
        // WasmScratchLocal1 stays intact for TailProbeHelper).
        auto SleB64Len = [](int64_t V) noexcept -> size_t {
          const uint64_t UV = static_cast<uint64_t>(V);
          const uint64_t Mag = (V < 0) ? ~UV : UV;
          return (static_cast<size_t>(std::bit_width(Mag)) + 7u) / 7u;
        };
        uint64_t DispatchBaseRIP = 0;
        bool UseDispatchBaseDelta = false;
        // Z2 W554: Precompute FullBytes once in O(N) and early-abort inner delta sum when
        // it cannot beat BestNetSaved (strictly preserves byte-exact tie-breaking).
        if (NumConstMicSlots >= 4u) {
          size_t FullBytes = 0;
          for (size_t I = 0; I < NumConstMicSlots; ++I) {
            FullBytes += 2u + SleB64Len(std::bit_cast<int64_t>(ConstMicSlots[I].RIP));
          }
          size_t BestNetSaved = 0;
          for (size_t CI = 0; CI < NumConstMicSlots; ++CI) {
            const uint64_t CandBase = ConstMicSlots[CI].RIP;
            const size_t SetupCost = 6u + SleB64Len(std::bit_cast<int64_t>(CandBase));
            if (FullBytes <= SetupCost + BestNetSaved) {
              continue;
            }
            const size_t Limit = FullBytes - SetupCost - BestNetSaved;
            size_t DeltaBytes = 0;
            bool Beat = true;
            for (size_t I = 0; I < NumConstMicSlots; ++I) {
              const int64_t DeltaV = std::bit_cast<int64_t>(ConstMicSlots[I].RIP - CandBase);
              DeltaBytes += (DeltaV == 0) ? 1u : (2u + SleB64Len(DeltaV));
              if (DeltaBytes >= Limit) {
                Beat = false;
                break;
              }
            }
            if (Beat) {
              BestNetSaved = FullBytes - DeltaBytes - SetupCost;
              DispatchBaseRIP = CandBase;
              UseDispatchBaseDelta = true;
            }
          }
          if (UseDispatchBaseDelta) {
            Function.LocalGet(WasmScratchLocal1);
            Function.I64Const(std::bit_cast<int64_t>(DispatchBaseRIP));
            Function.I64Sub();
            Function.LocalSet(WasmScratchLocal0);
          }
        }
        for (size_t SlotIdx = 0; SlotIdx < NumConstMicSlots; ++SlotIdx) {
          const auto& Entry = ConstMicSlots[SlotIdx];
          if (UseDispatchBaseDelta) {
            const int64_t Delta = std::bit_cast<int64_t>(Entry.RIP - DispatchBaseRIP);
            Function.LocalGet(WasmScratchLocal0);
            if (Delta == 0) {
              Function.I64Eqz();
            } else {
              Function.I64Const(Delta);
              Function.I64Eq();
            }
          } else {
            Function.LocalGet(WasmScratchLocal1);
            Function.I64Const(std::bit_cast<int64_t>(Entry.RIP));
            Function.I64Eq();
          }
          Require(Function.If(), "Wasm64 could not open multi-const MIC RIP match");
          Function.LocalGet(CurEpLocal);
          Function.GlobalGet(Entry.BaseGlobal + 1u);
          Function.I64Eq();
          Require(Function.IfLikely(), "Wasm64 could not open multi-const MIC hit branch");
          if (CoalesceHitTail) {
            Function.GlobalGet(Entry.BaseGlobal);
            Require(Function.Br(2), "Wasm64 could not branch to shared multi-const MIC hit");
          } else {
            Function.LocalGet(WasmStateParameter);
            Function.GlobalGet(Entry.BaseGlobal);
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          }
          Function.End();
          // Matched Entry.RIP but stale/cold: skip later const entries and dyn fallback.
          // C3-w235: Final coalesced entry falls straight into the trailing br 1 ($Miss) (-2 B, -1 op).
          if (!CoalesceHitTail || SlotIdx + 1u < NumConstMicSlots) {
            Require(Function.Br(CoalesceHitTail ? 2u : 1u), "Wasm64 could not branch to miss after stale multi-const MIC");
          }
          Function.End();
        }
        if (CoalesceHitTail) {
          // No RIP matched: exit straight to miss ($Miss) leaving $Hit fallthrough unreachable.
          Require(Function.Br(1), "Wasm64 could not branch to miss after multi-const MIC scan");
          Function.End();
          // Only reachable on verified (RIP, 64-bit epoch) hit: [state: i64, slot: i64].
          Function.ReturnCallIndirect(*SystemImports->TailBlockType);
        }
        Function.End();

        // Shared TailProbeHelper: preserves return_call_indirect in caller.
        const bool TailProbeI32 = SystemImports->UseMem32Table32;
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal1);
        TailProbeRelocs->push_back(Function.CallPlaceholder());
        if (TailProbeI32) {
          Function.LocalTee(WasmNZCVLocal);
        } else {
          Function.LocalTee(WasmScratchLocal0);
          Function.I64Eqz();
          Function.I32Eqz();
        }
        Function.If();
        // Single shared fail-closed refill guard (mirrors EmitMicGuardAndRefillOnResolverHit).
        Require(Function.Block(), "Wasm64 could not open multi-const MIC refill block");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache ptr for multi-const refill");
        Function.LocalTee(WasmScratchLocal2);
        Function.I64Eqz();
        Require(Function.BrIf(0), "Wasm64 could not skip multi-const refill on null TailCache ptr");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for multi-const refill");
        Function.LocalTee(SlotTmpLocal);
        Function.I64Eqz();
        Require(Function.BrIf(0), "Wasm64 could not skip multi-const refill on null epoch ptr");
        Function.LocalGet(SlotTmpLocal);
        Require(Function.I64Load(0), "Wasm64 could not load epoch for multi-const refill");
        Function.LocalTee(CurEpLocal);
        // C3-w114: Reject any epoch with (uint32_t)ep == 0 (incl. 0 and cold sentinel 1<<32).
        Function.I32WrapI64();
        Function.I32Eqz();
        Require(Function.BrIf(0), "Wasm64 could not skip multi-const refill on zero low-32 epoch");
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load LocalEpoch for multi-const refill");
        Function.LocalGet(CurEpLocal);
        Function.I64Ne();
        Require(Function.BrIf(0), "Wasm64 could not skip multi-const refill on epoch mismatch");
        // C3-w194: (1) Hoist w32 slot zero-extension once into unused WasmScratchLocal0
        // (cuts py_re_6448ab tailExt32u 11->1, py_json_5848b0 7->1).
        // (2) Use exact wrapping 64-bit BaseRIP-relative delta in SlotTmpLocal when
        // LEB128 savings strictly exceed setup bytes (strictly bijective over 2^64).
        const size_t RefillArms = NumConstMicSlots + (FallbackDynMicBase.has_value() ? 1u : 0u);
        const bool HoistExt32u = TailProbeI32 && RefillArms >= 2u;
        if (HoistExt32u) {
          Function.LocalGet(WasmNZCVLocal);
          Function.I64ExtendI32U();
          Function.LocalSet(WasmScratchLocal0);
        }
        // Z2 W530: Reuse the identical dispatch delta base selection instead of running a second O(N^2) pass.
        const uint64_t RefillDeltaBase = DispatchBaseRIP;
        const bool UseRefillRipDelta = UseDispatchBaseDelta;
        if (UseRefillRipDelta) {
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(std::bit_cast<int64_t>(RefillDeltaBase));
          Function.I64Sub();
          Function.LocalSet(SlotTmpLocal);
        }
        for (size_t SlotIdx = 0; SlotIdx < NumConstMicSlots; ++SlotIdx) {
          const auto& Entry = ConstMicSlots[SlotIdx];
          if (UseRefillRipDelta) {
            const int64_t Delta = std::bit_cast<int64_t>(Entry.RIP - RefillDeltaBase);
            Function.LocalGet(SlotTmpLocal);
            if (Delta == 0) {
              Function.I64Eqz();
            } else {
              Function.I64Const(Delta);
              Function.I64Eq();
            }
          } else {
            Function.LocalGet(WasmScratchLocal1);
            Function.I64Const(std::bit_cast<int64_t>(Entry.RIP));
            Function.I64Eq();
          }
          Require(Function.If(), "Wasm64 could not open multi-const MIC refill match");
          if (TailProbeI32 && !HoistExt32u) {
            Function.LocalGet(WasmNZCVLocal);
            Function.I64ExtendI32U();
          } else {
            Function.LocalGet(WasmScratchLocal0);
          }
          Function.GlobalSet(Entry.BaseGlobal);
          Function.LocalGet(CurEpLocal);
          Function.GlobalSet(Entry.BaseGlobal + 1u);
          Require(Function.Br(1), "Wasm64 could not finish multi-const MIC refill");
          Function.End();
        }
        if (FallbackDynMicBase.has_value()) {
          Function.LocalGet(WasmScratchLocal1);
          Function.GlobalSet(*FallbackDynMicBase);
          if (TailProbeI32 && !HoistExt32u) {
            Function.LocalGet(WasmNZCVLocal);
            Function.I64ExtendI32U();
          } else {
            Function.LocalGet(WasmScratchLocal0);
          }
          Function.GlobalSet(*FallbackDynMicBase + 1u);
          Function.LocalGet(CurEpLocal);
          Function.GlobalSet(*FallbackDynMicBase + 2u);
        }
        Function.End();
        Function.LocalGet(WasmStateParameter);
        if (TailProbeI32) {
          Function.LocalGet(WasmNZCVLocal);
          EmitReturnCallIndirectI32Slot();
        } else {
          Function.LocalGet(WasmScratchLocal0);
          Function.ReturnCallIndirect(*SystemImports->TailBlockType);
        }
        Function.End();
        Function.I64Const(0);
        Function.Return();
        return;
      }
    }

    if (TailProbeRelocs != nullptr && !ConstNewRIP &&
        !(Pure64Bit && !SystemImports->OmitDirectModuleEpochCheck &&
          !(IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets).empty())) {
      const std::optional<uint32_t> MicBase =
        PrivateGlobalMIC != nullptr ? PrivateGlobalMIC->Allocate(3u) : std::nullopt;
      const std::optional<uint32_t> MicWay1Base =
        ((IsReturnExit || IsIndirectCallExit) && MicBase.has_value() && PrivateGlobalMIC != nullptr)
          ? PrivateGlobalMIC->Allocate(3u)
          : std::nullopt;
      const bool Want4WayA =
        ActiveSingleReturnExitModule && IsReturnExit && MicWay1Base.has_value() &&
        PrivateGlobalMIC != nullptr && (PrivateGlobalMIC->Allocated + 6u <= WasmPrivateGlobalMICTracker::MaxGlobals);
      const std::optional<uint32_t> MicWay2Base = Want4WayA ? PrivateGlobalMIC->Allocate(3u) : std::nullopt;
      const std::optional<uint32_t> MicWay3Base = Want4WayA ? PrivateGlobalMIC->Allocate(3u) : std::nullopt;
      if (MicBase.has_value()) {
        if (Pure64Bit) {
          Function.LocalGet(WasmScratchLocal1);
          Function.LocalSet(WasmScratchLocal2);
        } else {
          Function.LocalGet(WasmScratchLocal1);
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(CompatTagOffset), "Wasm64 could not load compat32 tag for hoisted MIC");
          Function.I64Or();
          Function.LocalSet(WasmScratchLocal2);
        }
        Require(Function.Block(), "Wasm64 could not open hoisted MIC miss block");
        // C3-w103: SnapshotDispatch.c:240-245 clears L2Pointer (3344) and MonoBackpatcherWrite (1920)
        // together in unbind_inline_wasm_tail_cache_frame(), so frame[1920] != 0 implies bound frame.
        if (CheckCsIdx) {
          Function.LocalGet(WasmStateParameter);
          Require(Function.I32Load16U(CsIdxOffset), "Wasm64 could not load cs_idx for hoisted MIC");
          Function.LocalGet(WasmStateParameter);
          Require(Function.I32Load(ExpectedCsIdxOffset), "Wasm64 could not load expected cs_idx for hoisted MIC");
          Function.I32Ne();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on cs_idx mismatch for hoisted MIC");
        }
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for hoisted MIC");
        Function.LocalTee(CurEpLocal);
        Function.I64Eqz();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null epoch ptr for hoisted MIC");
        Function.LocalGet(CurEpLocal);
        Require(Function.I64Load(0), "Wasm64 could not load epoch for hoisted MIC");
        // C3-w114: Cold sentinel 1<<32 (low-32 == 0) never matches valid epochs; drop hot ep==0 check.
        Function.LocalSet(CurEpLocal);
        // C3-w201: Coalesce 2/4-way hoisted MIC hit tails into one shared ReturnCallIndirect
        // via a typed i64 $MicHit block (outer block ends directly before TailProbeHelper).
        const bool CoalesceHoisted = MicWay1Base.has_value();
        if (CoalesceHoisted) {
          Function.LocalGet(WasmStateParameter);
          Require(Function.Block(CodeEmitter::ValType::I64), "Wasm64 could not open hoisted MIC hit coalesce block");
        }
        std::array<uint32_t, 4> Ways {};
        size_t NumWays = 0u;
        Ways[NumWays++] = *MicBase;
        if (MicWay1Base.has_value()) { Ways[NumWays++] = *MicWay1Base; }
        if (MicWay2Base.has_value()) { Ways[NumWays++] = *MicWay2Base; }
        if (MicWay3Base.has_value()) { Ways[NumWays++] = *MicWay3Base; }
        for (size_t WI = 0; WI < NumWays; ++WI) {
          const uint32_t Way = Ways[WI];
          Function.LocalGet(CurEpLocal);
          Function.GlobalGet(Way + 2u);
          Function.I64Eq();
          Function.LocalGet(WasmScratchLocal2);
          Function.GlobalGet(Way);
          Function.I64Eq();
          Function.I32And();
          Require(Function.IfLikely(), "Wasm64 could not open hoisted MIC hit branch");
          if (CoalesceHoisted) {
            Function.GlobalGet(Way + 1u);
            Require(Function.Br(1), "Wasm64 could not branch to shared hoisted MIC hit");
          } else {
            Function.LocalGet(WasmStateParameter);
            Function.GlobalGet(Way + 1u);
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          }
          Function.End();
        }
        if (CoalesceHoisted) {
          Require(Function.Br(1), "Wasm64 could not branch to miss after hoisted MIC scan");
          Function.End();
          Function.ReturnCallIndirect(*SystemImports->TailBlockType);
        }
        Function.End();
      }
      // Hoisted shared TailProbeHelper: preserves return_call_indirect in caller.
      const bool TailProbeI32 = SystemImports->UseMem32Table32;
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal1);
      TailProbeRelocs->push_back(Function.CallPlaceholder());
      if (TailProbeI32) {
        Function.LocalTee(WasmNZCVLocal);
      } else {
        Function.LocalTee(WasmScratchLocal0);
        Function.I64Eqz();
        Function.I32Eqz();
      }
      Function.If();
      if (MicBase.has_value()) {
        EmitMicGuardAndRefillOnResolverHit(*MicBase, false, TailProbeI32, MicWay1Base, MicWay2Base, MicWay3Base);
      }
      Function.LocalGet(WasmStateParameter);
      if (TailProbeI32) {
        Function.LocalGet(WasmNZCVLocal);
        EmitReturnCallIndirectI32Slot();
      } else {
        Function.LocalGet(WasmScratchLocal0);
        Function.ReturnCallIndirect(*SystemImports->TailBlockType);
      }
      Function.End();
      Function.I64Const(0);
      Function.Return();
      return;
    }

    // Inline WasmTailCache probe (WasmScratchLocal1 already holds NewRIP from Op_ExitFunction):
    //   WasmScratchLocal0 = TailCachePtr (Pointers.L2Pointer), then Slot on hit
    //   WasmScratchLocal1 = NewRIP -> CacheKey
    //   WasmScratchLocal2 = GlobalTailEpochPtr -> EntryPtr
    Require(Function.Block(), "Wasm64 could not open TailCache miss block");

    const auto DirectDynamicTargetsPre =
      IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
    const bool IsSelfOrDirectPre =
      (Pure64Bit && ConstNewRIP && *ConstNewRIP == GuestEntry && SelfReturnCallRelocs != nullptr) ||
      DirectModuleTarget.has_value();
    const bool NeedUpfrontL2Ptr =
      IsSelfOrDirectPre || PrivateGlobalMIC == nullptr ||
      (Pure64Bit && !ConstNewRIP && !DirectDynamicTargetsPre.empty() &&
       !SystemImports->OmitDirectModuleEpochCheck);
    if (NeedUpfrontL2Ptr) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer at tail exit");
      Function.LocalTee(WasmScratchLocal0);
      Function.I64Eqz();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer");
    }

    if (CheckCsIdx) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load16U(CsIdxOffset), "Wasm64 could not load cs_idx at tail exit");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load(ExpectedCsIdxOffset), "Wasm64 could not load expected cs_idx at tail exit");
      Function.I32Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on cs_idx mismatch");
    }

    std::optional<uint32_t> MicBase;
    std::optional<uint32_t> MicWay1Base;
    std::optional<uint32_t> MicWay2Base;
    std::optional<uint32_t> MicWay3Base;
    bool MicIsConst = false;

    constexpr uint32_t Entries = offsetof(WasmTailCache, Entries);
    if (Pure64Bit && ConstNewRIP && *ConstNewRIP == GuestEntry && SelfReturnCallRelocs != nullptr) {
      // Self-call fast path: check full 64-bit LocalEpoch == *GlobalTailEpochPtr, then tail-call self directly.
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
      Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
      Function.I64Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache epoch mismatch");

      Function.LocalGet(WasmStateParameter);
      SelfReturnCallRelocs->push_back(Function.CallPlaceholder(/*Tail=*/true));
    } else if (DirectModuleTarget.has_value()) {
      // Cross-region direct call/jump within the same Wasm module (epoch-checked for SMC safety).
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
      Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
      Function.I64Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache epoch mismatch");

      Function.LocalGet(WasmStateParameter);
      Function.ReturnCall(*DirectModuleTarget);
      Function.End(); // TailCache/epoch mismatch: return 0 to dispatcher (avoid redundant cold rci fallback)
      Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
      Function.Return();
      return;
    } else {
      const auto DirectDynamicTargets =
        IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
      if (Pure64Bit && !ConstNewRIP && !DirectDynamicTargets.empty() &&
          !SystemImports->OmitDirectModuleEpochCheck) {
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
        Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
        Function.I64Eq();
        Function.IfLikely();
        EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
        Function.End();
      }
      if (Pure64Bit && ConstNewRIP) {
        MicBase = PrivateGlobalMIC != nullptr ? PrivateGlobalMIC->Allocate(2u) : std::nullopt;
        MicIsConst = true;
        if (MicBase.has_value()) {
          // L1 const MIC fast path: zero L2 hash/tag loads on hit; full 64-bit epoch check.
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for const MIC");
          Function.LocalTee(CurEpLocal);
          Function.I64Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null epoch ptr for const MIC");
          Function.LocalGet(CurEpLocal);
          Require(Function.I64Load(0), "Wasm64 could not load epoch for const MIC");
          // C3-w114: Cold sentinel 1<<32 (low-32 == 0) never matches valid epochs; drop hot ep==0 check.
          Function.LocalTee(CurEpLocal);
          Function.GlobalGet(*MicBase + 1u);
          Function.I64Eq();
          Require(Function.IfLikely(), "Wasm64 could not open const MIC hit branch");
          Function.LocalGet(WasmStateParameter);
          Function.GlobalGet(*MicBase);
          Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          Function.End();
          // Cold MIC miss: reject zero low-32 epoch (T3: *ep_ptr=0 & L2->LocalEpoch=0) before L2 probe.
          Function.LocalGet(CurEpLocal);
          Function.I32WrapI64();
          if (SystemImports->UseMem32Table32) {
            Function.LocalTee(WasmNZCVLocal);
          }
          Function.I32Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on zero low-32 epoch on const MIC miss");
          // Cold MIC miss: now load L2Pointer and require full 64-bit LocalEpoch == curEp64 (blocks 2^32 wrap).
          if (!NeedUpfrontL2Ptr) {
            Function.LocalGet(WasmStateParameter);
            Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer on const MIC miss");
            Function.LocalTee(WasmScratchLocal0);
            Function.I64Eqz();
            Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer on const MIC miss");
          }
          Function.LocalGet(WasmScratchLocal0);
          Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load LocalEpoch on const MIC miss");
          Function.LocalGet(CurEpLocal);
          Function.I64Ne();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on LocalEpoch mismatch on const MIC miss");
        } else if (!NeedUpfrontL2Ptr) {
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer on const cap miss");
          Function.LocalTee(WasmScratchLocal0);
          Function.I64Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer on const cap miss");
        }
        // Constant-RIP 2-way TailCache probe: skip Compat32Tag and runtime hash math.
        const uint32_t SetByteOff = static_cast<uint32_t>(
          Entries + WasmTailCache::Index(*ConstNewRIP) * sizeof(WasmTailCacheEntry) * WasmTailCacheWays);
        const uint32_t SlotOut = MicBase.has_value() ? SlotTmpLocal : WasmScratchLocal1;
        const bool ProbePtrI32 = SystemImports->UseMem32Table32;
        if (ProbePtrI32) {
          Function.LocalGet(WasmScratchLocal0);
          Function.I32WrapI64();
          Function.LocalSet(WasmMemFastPtr32Local);
        }
        const std::optional<uint32_t> ProbeEpLocal =
          MicBase.has_value() ? std::optional<uint32_t>{ProbePtrI32 ? WasmNZCVLocal : CurEpLocal} : std::nullopt;
        EmitTailCacheTwoWayProbe(
          Function, WasmStateParameter, ProbePtrI32 ? WasmMemFastPtr32Local : WasmScratchLocal0, WasmScratchLocal1, SlotOut,
          SetByteOff, *ConstNewRIP, [&]() {
            if (ProbePtrI32) {
              Function.LocalGet(SlotOut);
              Function.I32WrapI64();
              if (MicBase.has_value()) {
                Function.LocalTee(WasmNZCVLocal);
                Function.I64ExtendI32U();
                Function.GlobalSet(*MicBase);
                Function.LocalGet(CurEpLocal);
                Function.GlobalSet(*MicBase + 1u);
              } else {
                Function.LocalSet(WasmNZCVLocal);
              }
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(WasmNZCVLocal);
              EmitReturnCallIndirectI32Slot();
              return;
            }
            Function.LocalGet(SlotOut);
            Function.I32WrapI64();
            Function.I64ExtendI32U();
            if (MicBase.has_value()) {
              Function.LocalTee(SlotOut);
              Function.GlobalSet(*MicBase);
              Function.LocalGet(CurEpLocal);
              Function.GlobalSet(*MicBase + 1u);
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(SlotOut);
            } else {
              Function.LocalSet(SlotOut);
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(SlotOut);
            }
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          },
          ProbeEpLocal, ProbePtrI32, ProbePtrI32 && MicBase.has_value(), true);
      } else {
        if (!Pure64Bit) {
          // CacheKey = NewRIP | Compat32Tag
          Function.LocalGet(WasmScratchLocal1);
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(CompatTagOffset), "Wasm64 could not load compat32 tag at tail exit");
          Function.I64Or();
          Function.LocalSet(WasmScratchLocal1);
        }
        MicBase = PrivateGlobalMIC != nullptr ? PrivateGlobalMIC->Allocate(3u) : std::nullopt;
        MicWay1Base =
          ((IsReturnExit || IsIndirectCallExit) && MicBase.has_value() && PrivateGlobalMIC != nullptr)
            ? PrivateGlobalMIC->Allocate(3u)
            : std::nullopt;
        if (ActiveSingleReturnExitModule && IsReturnExit && MicWay1Base.has_value() &&
            PrivateGlobalMIC != nullptr &&
            (PrivateGlobalMIC->Allocated + 6u <= WasmPrivateGlobalMICTracker::MaxGlobals)) {
          MicWay2Base = PrivateGlobalMIC->Allocate(3u);
          MicWay3Base = PrivateGlobalMIC->Allocate(3u);
        }
        MicIsConst = false;
        if (MicBase.has_value()) {
          // L1 dynamic MIC fast path: zero L2 hash/tag loads on hit; full 64-bit epoch + key check.
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load epoch ptr for dynamic MIC");
          Function.LocalTee(CurEpLocal);
          Function.I64Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null epoch ptr for dynamic MIC");
          Function.LocalGet(CurEpLocal);
          Require(Function.I64Load(0), "Wasm64 could not load epoch for dynamic MIC");
          // C3-w114: Cold sentinel 1<<32 (low-32 == 0) never matches valid epochs; drop hot ep==0 check.
          Function.LocalSet(CurEpLocal);
          // C3-w201: Coalesce 2/4-way dynamic MIC hit tails into one shared ReturnCallIndirect
          // inside a local $DynMicMiss block so miss falls straight into the L2 probe (NEVER skips L2!).
          const bool CoalesceDyn = MicWay1Base.has_value();
          if (CoalesceDyn) {
            Require(Function.Block(), "Wasm64 could not open dynamic MIC local miss block");
            Function.LocalGet(WasmStateParameter);
            Require(Function.Block(CodeEmitter::ValType::I64), "Wasm64 could not open dynamic MIC hit coalesce block");
          }
          std::array<uint32_t, 4> Ways {};
          size_t NumWays = 0u;
          Ways[NumWays++] = *MicBase;
          if (MicWay1Base.has_value()) { Ways[NumWays++] = *MicWay1Base; }
          if (MicWay2Base.has_value()) { Ways[NumWays++] = *MicWay2Base; }
          if (MicWay3Base.has_value()) { Ways[NumWays++] = *MicWay3Base; }
          for (size_t WI = 0; WI < NumWays; ++WI) {
            const uint32_t Way = Ways[WI];
            Function.LocalGet(CurEpLocal);
            Function.GlobalGet(Way + 2u);
            Function.I64Eq();
            Function.LocalGet(WasmScratchLocal1);
            Function.GlobalGet(Way);
            Function.I64Eq();
            Function.I32And();
            Require(Function.IfLikely(), "Wasm64 could not open dynamic MIC hit branch");
            if (CoalesceDyn) {
              Function.GlobalGet(Way + 1u);
              Require(Function.Br(1), "Wasm64 could not branch to shared dynamic MIC hit");
            } else {
              Function.LocalGet(WasmStateParameter);
              Function.GlobalGet(Way + 1u);
              Function.ReturnCallIndirect(*SystemImports->TailBlockType);
            }
            Function.End();
          }
          if (CoalesceDyn) {
            Require(Function.Br(1), "Wasm64 could not branch to L2 probe after dynamic MIC miss");
            Function.End();
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
            Function.End();
          }
          // Cold MIC miss: reject zero low-32 epoch (T3: *ep_ptr=0 & L2->LocalEpoch=0) before L2 probe.
          Function.LocalGet(CurEpLocal);
          Function.I32WrapI64();
          if (SystemImports->UseMem32Table32) {
            Function.LocalTee(WasmNZCVLocal);
          }
          Function.I32Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on zero low-32 epoch on dynamic MIC miss");
          // Cold MIC miss: now load L2Pointer and require full 64-bit LocalEpoch == curEp64 (blocks 2^32 wrap).
          if (!NeedUpfrontL2Ptr) {
            Function.LocalGet(WasmStateParameter);
            Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer on dynamic MIC miss");
            Function.LocalTee(WasmScratchLocal0);
            Function.I64Eqz();
            Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer on dynamic MIC miss");
          }
          Function.LocalGet(WasmScratchLocal0);
          Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load LocalEpoch on dynamic MIC miss");
          Function.LocalGet(CurEpLocal);
          Function.I64Ne();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on LocalEpoch mismatch on dynamic MIC miss");
        } else if (!NeedUpfrontL2Ptr) {
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer on dynamic cap miss");
          Function.LocalTee(WasmScratchLocal0);
          Function.I64Eqz();
          Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer on dynamic cap miss");
        }
        const bool ProbePtrI32 = SystemImports->UseMem32Table32;
        EmitTailCacheSetByteOffset(Function, WasmScratchLocal1);
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Add();
        if (ProbePtrI32) {
          // C3-w170: Wrap bucket EntryPtr once into WasmMemFastPtr32Local (4 -> 1 wraps).
          Function.I32WrapI64();
          Function.LocalSet(WasmMemFastPtr32Local);
        } else {
          Function.LocalSet(WasmScratchLocal2);
        }

        const uint32_t SlotOut = MicBase.has_value() ? SlotTmpLocal : WasmScratchLocal1;
        const std::optional<uint32_t> ProbeEpLocal =
          MicBase.has_value() ? std::optional<uint32_t>{ProbePtrI32 ? WasmNZCVLocal : CurEpLocal} : std::nullopt;
        EmitTailCacheTwoWayProbe(
          Function, WasmStateParameter, ProbePtrI32 ? WasmMemFastPtr32Local : WasmScratchLocal2, WasmScratchLocal1, SlotOut,
          Entries, std::nullopt, [&]() {
            if (ProbePtrI32) {
              Function.LocalGet(SlotOut);
              Function.I32WrapI64();
              if (MicBase.has_value()) {
                Function.LocalTee(WasmNZCVLocal);
                Function.I64ExtendI32U();
                Function.LocalGet(WasmScratchLocal1);
                Function.GlobalSet(*MicBase);
                Function.GlobalSet(*MicBase + 1u);
                Function.LocalGet(CurEpLocal);
                Function.GlobalSet(*MicBase + 2u);
              } else {
                Function.LocalSet(WasmNZCVLocal);
              }
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(WasmNZCVLocal);
              EmitReturnCallIndirectI32Slot();
              return;
            }
            Function.LocalGet(SlotOut);
            Function.I32WrapI64();
            Function.I64ExtendI32U();
            if (MicBase.has_value()) {
              Function.LocalSet(SlotOut);
              if (MicWay1Base.has_value()) {
                Function.LocalGet(WasmScratchLocal1);
                Function.GlobalGet(*MicBase);
                Function.I64Ne();
                Function.If();
                if (MicWay2Base.has_value() && MicWay3Base.has_value()) {
                  Function.GlobalGet(*MicWay2Base);
                  Function.GlobalSet(*MicWay3Base);
                  Function.GlobalGet(*MicWay2Base + 1u);
                  Function.GlobalSet(*MicWay3Base + 1u);
                  Function.GlobalGet(*MicWay2Base + 2u);
                  Function.GlobalSet(*MicWay3Base + 2u);
                  Function.GlobalGet(*MicWay1Base);
                  Function.GlobalSet(*MicWay2Base);
                  Function.GlobalGet(*MicWay1Base + 1u);
                  Function.GlobalSet(*MicWay2Base + 1u);
                  Function.GlobalGet(*MicWay1Base + 2u);
                  Function.GlobalSet(*MicWay2Base + 2u);
                }
                Function.GlobalGet(*MicBase);
                Function.GlobalSet(*MicWay1Base);
                Function.GlobalGet(*MicBase + 1u);
                Function.GlobalSet(*MicWay1Base + 1u);
                Function.GlobalGet(*MicBase + 2u);
                Function.GlobalSet(*MicWay1Base + 2u);
                Function.End();
              }
              Function.LocalGet(WasmScratchLocal1);
              Function.GlobalSet(*MicBase);
              Function.LocalGet(SlotOut);
              Function.GlobalSet(*MicBase + 1u);
              Function.LocalGet(CurEpLocal);
              Function.GlobalSet(*MicBase + 2u);
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(SlotOut);
            } else {
              Function.LocalSet(SlotOut);
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(SlotOut);
            }
            Function.ReturnCallIndirect(*SystemImports->TailBlockType);
          },
          ProbeEpLocal, ProbePtrI32, ProbePtrI32 && MicBase.has_value(), true);
      }
    }

    Function.End(); // TailCache miss

    // The resolver sees the materialized successor state. Zero leaves
    // dispatch to the outer loop, and a hit returns a table64 index.
    Function.LocalGet(WasmStateParameter);
    const uint32_t ResolveImport =
      ImportTracker != nullptr ? ImportTracker->Map(*SystemImports->ResolveTailTarget) : *SystemImports->ResolveTailTarget;
    Function.Call(ResolveImport);
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    if (MicBase.has_value()) {
      EmitMicGuardAndRefillOnResolverHit(*MicBase, MicIsConst, false, MicWay1Base, MicWay2Base, MicWay3Base);
    }
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    Function.ReturnCallIndirect(*SystemImports->TailBlockType);
    Function.End();
  } else if (Is64BitGuest && !CheckCsIdx && SystemImports) {
    if (ConstNewRIP) {
      if (const auto DirectTarget = SystemImports->FindDirectModuleTarget(*ConstNewRIP); DirectTarget.has_value()) {
        Function.LocalGet(WasmStateParameter);
        Function.ReturnCall(*DirectTarget);
      }
    } else {
      const auto DirectDynamicTargets =
        IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
      if (!DirectDynamicTargets.empty()) {
        EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
      }
    }
  }
  Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Function.Return();
}

struct DeferredSelfLoopTail {
  size_t CondJumpIdx = 0;
  IR::OpSize CompareSize = IR::OpSize::i64Bit;
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  IR::CondClass EffectiveCond = IR::CondClass::AL;
  bool FirstOpIsGuestOpcode = false;
  // Z2 W234: Self-updating `sub rdx, imm; [non-flag stores/align/lea]; jae .loop`
  // fast path (glibc __memmove_ssse3 64B loops): emit `rdx = rdx - imm` + `lt_u(-imm)`
  // (4 ops vs ~40) and replay exact NZCV/PF/AF at loop exit & cold #PF/#GP faults.
  bool IsSubAssign = false;
  size_t SubAssignCompareIdx = 0;
  size_t SubAssignStoreIdx = 0;
  bool SubAssignDirectDst = false;
  IR::PhysicalRegister SubAssignDstReg {IR::RegClass::Invalid, 0};
  uint64_t SubAssignConst = 0;
  uint32_t SubAssignCarryInvert = 0;
  bool SubAssignHasPF = false;
  bool SubAssignHasAF = false;
  bool SubAssignPreserveCF = false;   // Z3-w262: `dec` preserves incoming NZCV bit 29 (CF)
  bool RequiresMruSingleLoad = false; // Z3-w262: snapshot-mode guard; reset if not in single-load ZeroCallMru
  uint32_t SubAssignWidth = 64;       // Z3-w264: 32 or 64 (`dec edi` / `dec rcx`)
  fextl::vector<size_t> SkipIndices;
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> ReplayNodes;

  bool ShouldSkip(size_t Idx) const {
    for (size_t Skip : SkipIndices) {
      if (Skip == Idx) {
        return true;
      }
    }
    return false;
  }
};

static std::optional<IR::CondClass> NormalizeDeferredSelfLoopCond(IR::CondClass Cond, uint32_t CarryInvertCount) {
  switch (Cond) {
  case IR::CondClass::FLU: Cond = IR::CondClass::SLT; break;
  case IR::CondClass::FGE: Cond = IR::CondClass::SGE; break;
  case IR::CondClass::FLEU: Cond = IR::CondClass::SLE; break;
  case IR::CondClass::FGT: Cond = IR::CondClass::SGT; break;
  case IR::CondClass::FU:
  case IR::CondClass::FNU:
  case IR::CondClass::AL:
  case IR::CondClass::VS:
  case IR::CondClass::VC:
    return std::nullopt;
  default:
    break;
  }
  switch (Cond) {
  case IR::CondClass::EQ:
  case IR::CondClass::NEQ:
  case IR::CondClass::SGE:
  case IR::CondClass::SLT:
  case IR::CondClass::SGT:
  case IR::CondClass::SLE:
  case IR::CondClass::MI:
  case IR::CondClass::PL:
    return Cond;
  case IR::CondClass::UGE:
  case IR::CondClass::ULT:
  case IR::CondClass::UGT:
  case IR::CondClass::ULE:
    if ((CarryInvertCount & 1u) != 0) {
      switch (Cond) {
      case IR::CondClass::UGE: return IR::CondClass::ULT;
      case IR::CondClass::ULT: return IR::CondClass::UGE;
      case IR::CondClass::UGT: return IR::CondClass::ULT;
      case IR::CondClass::ULE: return IR::CondClass::UGE;
      default: break;
      }
    }
    return Cond;
  default:
    return std::nullopt;
  }
}

static bool IsInlineValueWrapper(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  if (Value.IsInvalid() || Value.IsImmediate()) {
    return false;
  }
  const auto Op = IR.GetOp<IR::IROp_Header>(Value)->Op;
  return Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
}

static std::optional<IR::PhysicalRegister> PhysicalRegForValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  if (Value.IsInvalid() || IsInlineValueWrapper(IR, Value)) {
    return std::nullopt;
  }
  return Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
}

static bool IsDeferredFlagFaultingOp(IR::IROps Op) noexcept {
  switch (Op) {
  case IR::IROps::OP_LOADMEM:
  case IR::IROps::OP_LOADMEMPAIR:
  case IR::IROps::OP_LOADMEMTSO:
  case IR::IROps::OP_WASMLOADMEM:
  case IR::IROps::OP_WASMLOADMEMTSO:
  case IR::IROps::OP_STOREMEM:
  case IR::IROps::OP_STOREMEMPAIR:
  case IR::IROps::OP_STOREMEMTSO:
  case IR::IROps::OP_PUSH:
  case IR::IROps::OP_POP:
  case IR::IROps::OP_PUSHTWO:
  case IR::IROps::OP_POPTWO:
  case IR::IROps::OP_VLOADVECTORELEMENT:
  case IR::IROps::OP_VSTOREVECTORELEMENT:
  case IR::IROps::OP_VLOADNONTEMPORAL:
  case IR::IROps::OP_VSTORENONTEMPORAL:
  case IR::IROps::OP_VSTORENONTEMPORALPAIR:
  case IR::IROps::OP_VLOADTWOGPRS:
  case IR::IROps::OP_VLOADVECTORMASKED:
  case IR::IROps::OP_VSTOREVECTORMASKED:
  case IR::IROps::OP_VLOADVECTORGATHERMASKED:
  case IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS:
  case IR::IROps::OP_ATOMICFETCHADD:
  case IR::IROps::OP_ATOMICFETCHAND:
  case IR::IROps::OP_ATOMICFETCHCLR:
  case IR::IROps::OP_ATOMICFETCHNEG:
  case IR::IROps::OP_ATOMICFETCHOR:
  case IR::IROps::OP_ATOMICFETCHSUB:
  case IR::IROps::OP_ATOMICFETCHXOR:
  case IR::IROps::OP_ATOMICSWAP:
  case IR::IROps::OP_CAS:
  case IR::IROps::OP_CASPAIR:
  case IR::IROps::OP_MEMCPY:
  case IR::IROps::OP_MEMSET:
  case IR::IROps::OP_WASMCHECKALIGNMENT:
  case IR::IROps::OP_DIV:
  case IR::IROps::OP_UDIV:
    return true;
  default:
    return false;
  }
}

// Z3-w264: Shared 32-bit / 64-bit deferred `sub`/`dec` flag replay helper (exact SF/ZF/CF/OF/PF/AF,
// preserving incoming NZCV bit 29 when PreserveCF is true for `dec`).
static void EmitSubAssignFlagsReplay(CodeEmitter::FunctionEmitter& Function,
                                     uint32_t DstLocal, uint64_t CVal, uint32_t Width,
                                     bool HasPF, bool HasAF, bool PreserveCF,
                                     uint32_t CarryInvert) {
  if (Width == 32u) {
    const uint32_t C32 = static_cast<uint32_t>(CVal);
    Function.LocalGet(DstLocal);
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    Function.LocalTee(WasmDeferredRetSrc2Local); // new32 (zext)
    Function.I64Const(static_cast<int64_t>(C32));
    Function.I64Add();
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmDeferredRetSrc1Local); // old32 (zext)
    if (HasPF) {
      Function.LocalGet(WasmDeferredRetSrc2Local);
      Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
    }
    if (HasAF) {
      Function.LocalGet(WasmDeferredRetSrc1Local);
      Function.I64Const(static_cast<int64_t>(C32));
      Function.I64Xor();
      Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
    }
    // N = (new32 & 0x80000000)
    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.I32WrapI64();
    Function.I32Const(INT32_MIN);
    Function.I32And();
    // Z = (new32 == 0) << 30
    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.I32WrapI64();
    Function.I32Eqz();
    Function.I32Const(30);
    Function.I32Shl();
    Function.I32Or();
    // C = PreserveCF ? (NZCV & (1<<29)) : ((old32 >= C32) << 29)
    if (PreserveCF) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32And();
    } else {
      Function.LocalGet(WasmDeferredRetSrc1Local);
      Function.I32WrapI64();
      Function.I32Const(static_cast<int32_t>(C32));
      Function.I32GeU();
      Function.I32Const(29);
      Function.I32Shl();
    }
    Function.I32Or();
    // V = (((old32 ^ new32) & (old32 ^ C32)) <s 0) << 28
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.I32WrapI64();
    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.I32WrapI64();
    Function.I32Xor();
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.I32WrapI64();
    Function.I32Const(static_cast<int32_t>(C32));
    Function.I32Xor();
    Function.I32And();
    Function.I32Const(0);
    Function.I32LtS();
    Function.I32Const(28);
    Function.I32Shl();
    Function.I32Or();
    if (!PreserveCF && (CarryInvert & 1u) != 0) {
      Function.I32Const(1 << 29);
      Function.I32Xor();
    }
    Function.LocalSet(WasmNZCVLocal);
    return;
  }
  const int64_t C = static_cast<int64_t>(CVal);
  Function.LocalGet(DstLocal);
  Function.LocalTee(WasmDeferredRetSrc2Local);
  Function.I64Const(C);
  Function.I64Add();
  Function.LocalSet(WasmDeferredRetSrc1Local);
  if (HasPF) {
    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
  }
  if (HasAF) {
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.I64Const(C);
    Function.I64Xor();
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
  }
  Function.LocalGet(WasmDeferredRetSrc2Local);
  Function.I64Const(0);
  Function.I64LtS();
  Function.I32Const(31);
  Function.I32Shl();
  Function.LocalGet(WasmDeferredRetSrc2Local);
  Function.I64Eqz();
  Function.I32Const(30);
  Function.I32Shl();
  Function.I32Or();
  if (PreserveCF) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1 << 29);
    Function.I32And();
  } else {
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.I64Const(C);
    Function.I64GeU();
    Function.I32Const(29);
    Function.I32Shl();
  }
  Function.I32Or();
  Function.LocalGet(WasmDeferredRetSrc1Local);
  Function.LocalGet(WasmDeferredRetSrc2Local);
  Function.I64Xor();
  Function.LocalGet(WasmDeferredRetSrc1Local);
  Function.I64Const(C);
  Function.I64Xor();
  Function.I64And();
  Function.I64Const(0);
  Function.I64LtS();
  Function.I32Const(28);
  Function.I32Shl();
  Function.I32Or();
  if (!PreserveCF && (CarryInvert & 1u) != 0) {
    Function.I32Const(1 << 29);
    Function.I32Xor();
  }
  Function.LocalSet(WasmNZCVLocal);
}

static std::optional<DeferredSelfLoopTail> MatchDeferredSelfLoopTail(const IR::IRListView& IR, IR::Ref BlockNode,
                                                                     const IR::IROp_Header* SelfLoopBranch,
                                                                     bool GuardSnapshotFaultFlags = false,
                                                                     bool AllowMruSingleLoadSubAssign = false) {
  if (!SelfLoopBranch) {
    return std::nullopt;
  }
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  std::optional<size_t> CondJumpIdxOpt;
  for (auto [CodeNode, IROp] : IR.GetCode(BlockNode)) {
    Ops.push_back({CodeNode, IROp});
    if (IROp == SelfLoopBranch) {
      CondJumpIdxOpt = Ops.size() - 1;
      break;
    }
  }
  if (!CondJumpIdxOpt.has_value() || *CondJumpIdxOpt == 0) {
    return std::nullopt;
  }
  const size_t CondJumpIdx = *CondJumpIdxOpt;
  const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Ops[CondJumpIdx].first);
  if (!Jump) {
    return std::nullopt;
  }
  if (!Jump->FromNZCV) {
    // Direct compare-and-branch self-loops (e.g. riscv64 bne/blt/bge or folded x86_64 CondJump)
    // already carry their compare operands and condition directly on CondJump.
    if (Jump->CompareSize != IR::OpSize::i32Bit && Jump->CompareSize != IR::OpSize::i64Bit) {
      return std::nullopt;
    }
    if (Jump->Cmp1.IsInvalid() || Jump->Cmp2.IsInvalid()) {
      return std::nullopt;
    }
    const auto EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, 0);
    if (!EffectiveCond.has_value()) {
      return std::nullopt;
    }
    for (size_t Idx = 0; Idx < CondJumpIdx; ++Idx) {
      switch (Ops[Idx].second->Op) {
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_EXITFUNCTION:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_JUMP:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
        return std::nullopt;
      default:
        break;
      }
    }
    DeferredSelfLoopTail Result;
    Result.CondJumpIdx = CondJumpIdx;
    Result.CompareSize = Jump->CompareSize;
    Result.Cmp1 = Jump->Cmp1;
    Result.Cmp2 = Jump->Cmp2;
    Result.EffectiveCond = *EffectiveCond;
    for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
      if (Ops[Idx].second->Op != IR::IROps::OP_BEGINBLOCK) {
        Result.FirstOpIsGuestOpcode = (Ops[Idx].second->Op == IR::IROps::OP_GUESTOPCODE);
        break;
      }
    }
    return Result;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS ||
           Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT;
  };

  // Z2 W234: Match `sub rdx, imm; [non-flag stores / align / lea != rdx]; jcc .loop`
  // where OP_SUBWITHFLAGS writes GuestPFRegister and feeds a single StoreRegister(rdx)
  // (or writes rdx directly). Eliminates ~36 wasted NZCV/PF/AF ops per 64B iteration
  // in glibc __memmove_ssse3 while keeping exit & cold #PF/#GP RFLAGS bit-exact.
  auto TryMatchSubAssignSelfLoop = [&]() -> std::optional<DeferredSelfLoopTail> {
    if (!Jump->FromNZCV) {
      return std::nullopt;
    }
    uint32_t CICount = 0;
    ssize_t PFIdx = -1;
    ssize_t AFIdx = -1;
    ssize_t RmifIdx = -1;
    ssize_t CmpIdx = -1;
    fextl::vector<size_t> Deferred;
    for (ssize_t Idx = static_cast<ssize_t>(CondJumpIdx) - 1; Idx >= 0; --Idx) {
      const auto Op = Ops[Idx].second->Op;
      if (IsIgnorableMeta(Op) || Op == IR::IROps::OP_STOREMEM || Op == IR::IROps::OP_WASMCHECKALIGNMENT ||
          Op == IR::IROps::OP_ADD || Op == IR::IROps::OP_SUB || Op == IR::IROps::OP_COPY ||
          Op == IR::IROps::OP_BFE || Op == IR::IROps::OP_STOREREGISTER) {
        continue;
      }
      if (Op == IR::IROps::OP_STORECONTEXT) {
        const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx].first);
        const uint32_t Bytes = ContextAccessBytes(Ops[Idx].second->Size);
        constexpr uint32_t NZCVOff = offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
        const bool OverlapsNZCV = Store->Offset < NZCVOff + sizeof(uint32_t) && Store->Offset + Bytes > NZCVOff;
        if (!ContextAccessOverlapsRawFlags(Store->Offset, Bytes) && !OverlapsNZCV) {
          continue;
        }
        return std::nullopt;
      }
      if (Op == IR::IROps::OP_CARRYINVERT) {
        ++CICount;
        Deferred.push_back(static_cast<size_t>(Idx));
        continue;
      }
      if (Op == IR::IROps::OP_RMIFNZCV && RmifIdx < 0 && CICount == 0) {
        const auto* Rmif = IR.GetOp<IR::IROp_RmifNZCV>(Ops[Idx].first);
        if (Rmif != nullptr && Rmif->Mask == 0x2u && Rmif->Rotate == 63u && !Rmif->Src.IsInvalid()) {
          RmifIdx = Idx;
          Deferred.push_back(static_cast<size_t>(Idx));
          continue;
        }
        return std::nullopt;
      }
      if (Op == IR::IROps::OP_STOREPF && PFIdx < 0) {
        PFIdx = Idx;
        Deferred.push_back(static_cast<size_t>(Idx));
        continue;
      }
      if (Op == IR::IROps::OP_STOREAF && AFIdx < 0) {
        AFIdx = Idx;
        Deferred.push_back(static_cast<size_t>(Idx));
        continue;
      }
      if (Op == IR::IROps::OP_SUBWITHFLAGS || Op == IR::IROps::OP_ADDWITHFLAGS) {
        CmpIdx = Idx;
        break;
      }
      return std::nullopt;
    }
    if (CmpIdx < 0) {
      return std::nullopt;
    }
    const auto [CNode, CH] = Ops[CmpIdx];
    const bool IsAddNeg1 = (CH->Op == IR::IROps::OP_ADDWITHFLAGS);
    if (CH->Size != IR::OpSize::i64Bit && CH->Size != IR::OpSize::i32Bit) {
      return std::nullopt;
    }
    const bool Is32 = (CH->Size == IR::OpSize::i32Bit);
    const auto EffCond = NormalizeDeferredSelfLoopCond(Jump->Cond, CICount);
    if (!EffCond.has_value()) {
      return std::nullopt;
    }
    if (Is32 && *EffCond != IR::CondClass::EQ && *EffCond != IR::CondClass::NEQ) {
      return std::nullopt;
    }
    IR::OrderedNodeWrapper SubSrc1 {};
    IR::OrderedNodeWrapper SubSrc2 {};
    if (IsAddNeg1) {
      const auto* Add = IR.GetOp<IR::IROp_AddWithFlags>(CNode);
      SubSrc1 = Add->Src1;
      SubSrc2 = Add->Src2;
    } else {
      const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(CNode);
      SubSrc1 = Sub->Src1;
      SubSrc2 = Sub->Src2;
    }
    const auto Cmp1Reg = PhysicalRegForValue(IR, SubSrc1);
    if (!Cmp1Reg.has_value() ||
        !((Cmp1Reg->AsRegClass() == IR::RegClass::GPRFixed && Cmp1Reg->Reg < GuestGPRCount) ||
          Cmp1Reg->AsRegClass() == IR::RegClass::GPR)) {
      return std::nullopt;
    }
    auto TryResolveSubConst = [&](IR::OrderedNodeWrapper W, uint64_t& Out) -> bool {
      if (W.IsInvalid()) {
        return false;
      }
      if (!W.IsImmediate()) {
        const auto* H = IR.GetOp<IR::IROp_Header>(W);
        if (H->Op == IR::IROps::OP_INLINECONSTANT) {
          Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant;
          return true;
        }
        if (H->Op == IR::IROps::OP_CONSTANT) {
          Out = IR.GetOp<IR::IROp_Constant>(W)->Constant;
          return true;
        }
      }
      const auto Reg = PhysicalRegForValue(IR, W);
      if (!Reg.has_value()) {
        return false;
      }
      for (ssize_t P = CmpIdx - 1; P >= 0; --P) {
        const auto [PN, PH] = Ops[P];
        if (PH->Op == IR::IROps::OP_CONSTANT || PH->Op == IR::IROps::OP_INLINECONSTANT) {
          const IR::PhysicalRegister PR(PN);
          if (PR == *Reg) {
            Out = (PH->Op == IR::IROps::OP_CONSTANT) ? IR.GetOp<IR::IROp_Constant>(PN)->Constant
                                                     : IR.GetOp<IR::IROp_InlineConstant>(PN)->Constant;
            return true;
          }
          continue;
        }
        if (IR::GetHasDest(PH->Op) || PH->Op == IR::IROps::OP_STOREREGISTER) {
          if (IR::PhysicalRegister(PN) == *Reg) {
            return false;
          }
        }
      }
      return false;
    };
    uint64_t CVal = 0;
    if (!TryResolveSubConst(SubSrc2, CVal)) {
      return std::nullopt;
    }
    if (IsAddNeg1) {
      const bool IsNeg1 = Is32 ? (static_cast<uint32_t>(CVal) == 0xFFFFFFFFu)
                               : (CVal == UINT64_MAX);
      if (!IsNeg1) {
        return std::nullopt;
      }
      CVal = 1;
    } else if (Is32) {
      const uint32_t C32 = static_cast<uint32_t>(CVal);
      if (C32 == 0 || C32 > static_cast<uint32_t>(INT32_MAX)) {
        return std::nullopt;
      }
      CVal = C32;
    } else if (CVal == 0 || CVal > static_cast<uint64_t>(INT64_MAX)) {
      return std::nullopt;
    }
    const IR::PhysicalRegister SubDest(CNode);
    if (SubDest.IsInvalid()) {
      return std::nullopt;
    }
    const bool DirectDst = (SubDest == *Cmp1Reg);
    const bool DestIsPF = (SubDest.AsRegClass() == IR::RegClass::GPRFixed && SubDest.Reg == GuestPFRegister);
    ssize_t StoreRegIdx = -1;
    if (!DirectDst) {
      if (!DestIsPF) {
        return std::nullopt;
      }
    }
    // Check preceding OP_STOREAF / AF helper right before CmpIdx
    // Z3-w268: Also match `OP_NOT(Cmp1Reg)` (direct GuestAFRegister write or feeding OP_STOREAF)
    // emitted by FEXCore for `sub reg, imm` when `(imm & 16) != 0` (e.g. `sub edi, 16`).
    ssize_t AFNotIdx = -1;
    if (AFIdx < 0) {
      for (ssize_t S = CmpIdx - 1; S >= 0; --S) {
        const auto SO = Ops[S].second->Op;
        if (IsIgnorableMeta(SO)) continue;
        if (SO == IR::IROps::OP_STOREAF && AFIdx < 0) {
          AFIdx = S;
          Deferred.push_back(static_cast<size_t>(S));
          continue;
        }
        if (SO == IR::IROps::OP_NOT && (CVal & 16u) != 0u &&
            Ops[S].second->Size <= IR::OpSize::i64Bit) {
          const auto* Not = IR.GetOp<IR::IROp_Not>(Ops[S].first);
          const auto NotSrcR = PhysicalRegForValue(IR, Not->Src);
          const IR::PhysicalRegister HelperDest(Ops[S].first);
          const bool DirectGuestAF =
            AFIdx < 0 && HelperDest.AsRegClass() == IR::RegClass::GPRFixed &&
            HelperDest.Reg == GuestAFRegister;
          bool FeedsStoreAF = false;
          if (AFIdx >= 0) {
            const auto* AF = IR.GetOp<IR::IROp_StoreAF>(Ops[AFIdx].first);
            const auto AFR = PhysicalRegForValue(IR, AF->Value);
            FeedsStoreAF = AFR.has_value() && !HelperDest.IsInvalid() && *AFR == HelperDest;
          }
          if (NotSrcR.has_value() && *NotSrcR == *Cmp1Reg && (DirectGuestAF || FeedsStoreAF)) {
            AFNotIdx = S;
            Deferred.push_back(static_cast<size_t>(S));
          }
        }
        break;
      }
    } else if ((CVal & 16u) != 0u) {
      const auto* AF = IR.GetOp<IR::IROp_StoreAF>(Ops[AFIdx].first);
      const auto AFR = PhysicalRegForValue(IR, AF->Value);
      if (AFR.has_value()) {
        for (ssize_t S = CmpIdx - 1; S >= 0; --S) {
          const auto SO = Ops[S].second->Op;
          if (IsIgnorableMeta(SO)) continue;
          if (SO == IR::IROps::OP_NOT && Ops[S].second->Size <= IR::OpSize::i64Bit) {
            const auto* Not = IR.GetOp<IR::IROp_Not>(Ops[S].first);
            const auto NotSrcR = PhysicalRegForValue(IR, Not->Src);
            const IR::PhysicalRegister HelperDest(Ops[S].first);
            if (NotSrcR.has_value() && *NotSrcR == *Cmp1Reg && !HelperDest.IsInvalid() && *AFR == HelperDest) {
              AFNotIdx = S;
              Deferred.push_back(static_cast<size_t>(S));
            }
          }
          break;
        }
      }
    }
    // Z3-w262/w264: When matching `dec`'s CF-preserving OP_RMIFNZCV(old_cf, rot=63, mask=0x2),
    // verify `old_cf` comes strictly from OP_NZCVSELECT(UGE, 1, 0) / (ULT, 0, 1) in [0, CmpIdx)
    // (supporting both SSA node refs and Post-RA PhysicalRegister wrappers!) with no
    // intervening clobber or extra read before CondJumpIdx, and EffCond in {EQ, NEQ}.
    ssize_t SavedCfSelectIdx = -1;
    IR::PhysicalRegister SavedCfReg {IR::RegClass::Invalid, 0};
    if (RmifIdx >= 0) {
      if (CICount != 0 || (*EffCond != IR::CondClass::EQ && *EffCond != IR::CondClass::NEQ)) {
        return std::nullopt;
      }
      const auto* Rmif = IR.GetOp<IR::IROp_RmifNZCV>(Ops[RmifIdx].first);
      if (Rmif->Src.IsInvalid()) {
        return std::nullopt;
      }
      const auto RmifSrcReg = PhysicalRegForValue(IR, Rmif->Src);
      const IR::Ref SrcNodeRef = Rmif->Src.IsImmediate() ? nullptr : IR.GetNode(Rmif->Src);
      for (ssize_t S = CmpIdx - 1; S >= 0; --S) {
        const auto [SN, SH] = Ops[S];
        const bool Match = (!Rmif->Src.IsImmediate() && SN == SrcNodeRef) ||
                           (RmifSrcReg.has_value() && IR::GetHasDest(SH->Op) &&
                            IR::PhysicalRegister(SN) == *RmifSrcReg);
        if (Match) {
          if (SH->Op != IR::IROps::OP_NZCVSELECT) {
            return std::nullopt;
          }
          const auto* Sel = IR.GetOp<IR::IROp_NZCVSelect>(SN);
          uint64_t TV = 0, FV = 0;
          auto ResolveImm = [&](IR::OrderedNodeWrapper W, uint64_t& Out) -> bool {
            if (W.IsInvalid()) return false;
            if (!W.IsImmediate()) {
              const auto* H = IR.GetOp<IR::IROp_Header>(W);
              if (H->Op == IR::IROps::OP_INLINECONSTANT) {
                Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant;
                return true;
              }
              if (H->Op == IR::IROps::OP_CONSTANT) {
                Out = IR.GetOp<IR::IROp_Constant>(W)->Constant;
                return true;
              }
            }
            const auto Reg = PhysicalRegForValue(IR, W);
            if (!Reg.has_value()) {
              return false;
            }
            for (ssize_t P = S - 1; P >= 0; --P) {
              const auto [PN, PH] = Ops[P];
              if (PH->Op == IR::IROps::OP_CONSTANT || PH->Op == IR::IROps::OP_INLINECONSTANT) {
                if (IR::PhysicalRegister(PN) == *Reg) {
                  Out = (PH->Op == IR::IROps::OP_CONSTANT) ? IR.GetOp<IR::IROp_Constant>(PN)->Constant
                                                           : IR.GetOp<IR::IROp_InlineConstant>(PN)->Constant;
                  return true;
                }
                continue;
              }
              if ((IR::GetHasDest(PH->Op) || PH->Op == IR::IROps::OP_STOREREGISTER) &&
                  IR::PhysicalRegister(PN) == *Reg) {
                return false;
              }
            }
            return false;
          };
          const bool IsCfSel =
            ResolveImm(Sel->TrueVal, TV) && ResolveImm(Sel->FalseVal, FV) &&
            ((Sel->Cond == IR::CondClass::UGE && TV == 1 && FV == 0) ||
             (Sel->Cond == IR::CondClass::ULT && TV == 0 && FV == 1));
          if (!IsCfSel) {
            return std::nullopt;
          }
          SavedCfSelectIdx = S;
          SavedCfReg = IR::PhysicalRegister(SN);
          Deferred.push_back(static_cast<size_t>(S));
          break;
        }
      }
      if (SavedCfSelectIdx < 0 || SavedCfReg.IsInvalid()) {
        return std::nullopt;
      }
      // Verify SavedCfReg is not overwritten in (SavedCfSelectIdx, RmifIdx) nor read elsewhere before CondJumpIdx.
      for (size_t Idx = static_cast<size_t>(SavedCfSelectIdx) + 1; Idx < CondJumpIdx; ++Idx) {
        if (static_cast<ssize_t>(Idx) == RmifIdx) {
          continue;
        }
        const auto [N, H] = Ops[Idx];
        if (static_cast<ssize_t>(Idx) < RmifIdx &&
            (IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER) &&
            IR::PhysicalRegister(N) == SavedCfReg) {
          return std::nullopt;
        }
        const uint8_t NumArgs = IR::GetRAArgs(H->Op);
        for (uint8_t A = 0; A < NumArgs; ++A) {
          if (auto AR = PhysicalRegForValue(IR, H->Args[A]); AR.has_value() && *AR == SavedCfReg) {
            return std::nullopt;
          }
        }
      }
    }
    // Verify no op in [CmpIdx+1, CondJumpIdx) clobbers Cmp1Reg (except the single copy
    // of SubDest -> Cmp1Reg) or reads SubDest for anything else.
    for (size_t Idx = static_cast<size_t>(CmpIdx) + 1; Idx < CondJumpIdx; ++Idx) {
      const auto [N, H] = Ops[Idx];
      if (H->Op == IR::IROps::OP_STOREPF || H->Op == IR::IROps::OP_STOREAF ||
          H->Op == IR::IROps::OP_CARRYINVERT || H->Op == IR::IROps::OP_RMIFNZCV ||
          IsIgnorableMeta(H->Op) ||
          H->Op == IR::IROps::OP_WASMCHECKALIGNMENT || H->Op == IR::IROps::OP_STOREMEM) {
        if (GuardSnapshotFaultFlags &&
            (H->Op == IR::IROps::OP_STOREMEM || H->Op == IR::IROps::OP_WASMCHECKALIGNMENT)) {
          return std::nullopt;
        }
        if (H->Op == IR::IROps::OP_STOREMEM) {
          const auto* St = IR.GetOp<IR::IROp_StoreMem>(N);
          if (auto VR = PhysicalRegForValue(IR, St->Value); VR.has_value() && !DirectDst && *VR == SubDest) {
            return std::nullopt;
          }
          if (auto AR = PhysicalRegForValue(IR, St->Addr); AR.has_value() && !DirectDst && *AR == SubDest) {
            return std::nullopt;
          }
        }
        continue;
      }
      if (!DirectDst && (H->Op == IR::IROps::OP_STOREREGISTER || H->Op == IR::IROps::OP_COPY)) {
        const IR::OrderedNodeWrapper SrcW =
          (H->Op == IR::IROps::OP_STOREREGISTER) ? IR.GetOp<IR::IROp_StoreRegister>(N)->Value
                                                 : IR.GetOp<IR::IROp_Copy>(N)->Source;
        const auto DstR = IR::PhysicalRegister(N);
        const auto SrcR = PhysicalRegForValue(IR, SrcW);
        if (SrcR.has_value() && *SrcR == SubDest) {
          if (DstR == *Cmp1Reg && StoreRegIdx < 0) {
            StoreRegIdx = static_cast<ssize_t>(Idx);
            continue;
          }
          return std::nullopt;
        }
        if (DstR == *Cmp1Reg) {
          return std::nullopt;
        }
        continue;
      }
      if (IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER) {
        const IR::PhysicalRegister DR(N);
        if (!DR.IsInvalid() && DR == *Cmp1Reg) {
          return std::nullopt;
        }
      }
      if (!DirectDst && (H->Op == IR::IROps::OP_ADD || H->Op == IR::IROps::OP_SUB ||
                         H->Op == IR::IROps::OP_COPY || H->Op == IR::IROps::OP_BFE)) {
        const uint8_t NumArgs = IR::GetRAArgs(H->Op);
        for (uint8_t A = 0; A < NumArgs; ++A) {
          if (auto AR = PhysicalRegForValue(IR, H->Args[A]); AR.has_value() && *AR == SubDest) {
            return std::nullopt;
          }
        }
      }
    }
    if (!DirectDst && StoreRegIdx < 0) {
      return std::nullopt;
    }
    // Verify no op in [0, CmpIdx) reads, observes, or writes guest flags
    // (C3-w178 / Z2 W266: nor faults before deferred flags are overwritten in snapshot mode).
    // Z3-w262: When AllowMruSingleLoadSubAssign is set, tolerate strictly ONE scalar/vector
    // load (0 stores, no other faulting op) so single-load ZeroCallMru self-loops (`ring16`/`ring512`)
    // defer `dec`/`sub` flags inside the non-faulting L0-hit loop and replay on miss/fault/exit.
    uint32_t AllowedMruLoads = 0;
    for (size_t Idx = 0; Idx < static_cast<size_t>(CmpIdx); ++Idx) {
      if (SavedCfSelectIdx >= 0 && static_cast<ssize_t>(Idx) == SavedCfSelectIdx) {
        continue;
      }
      const auto [N, H] = Ops[Idx];
      if (GuardSnapshotFaultFlags && IsDeferredFlagFaultingOp(H->Op)) {
        const bool IsScalarLoad =
          H->Op == IR::IROps::OP_LOADMEM || H->Op == IR::IROps::OP_WASMLOADMEM ||
          H->Op == IR::IROps::OP_LOADMEMTSO || H->Op == IR::IROps::OP_WASMLOADMEMTSO;
        if (AllowMruSingleLoadSubAssign && IsScalarLoad && AllowedMruLoads == 0) {
          ++AllowedMruLoads;
          continue;
        }
        return std::nullopt;
      }
      switch (H->Op) {
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_LOADPF:
      case IR::IROps::OP_LOADAF:
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_STOREPF:
      case IR::IROps::OP_STOREAF:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
      case IR::IROps::OP_NZCVSELECTV:
      case IR::IROps::OP_NEG:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_CONDSUBNZCV:
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_RMIFNZCV:
      case IR::IROps::OP_SETSMALLNZV:
      case IR::IROps::OP_AXFLAG:
      case IR::IROps::OP_PARITY:
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_EXITFUNCTION:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_JUMP:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
        return std::nullopt;
      case IR::IROps::OP_LOADCONTEXT: {
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(N);
        if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(H->Size))) {
          return std::nullopt;
        }
        break;
      }
      case IR::IROps::OP_LOADCONTEXTPAIR: {
        const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(N);
        if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(H->Size) * 2)) {
          return std::nullopt;
        }
        break;
      }
      default:
        break;
      }
    }
    // Check AF helper right before StoreAF/SubWithFlags:
    // - `(CVal & 16) == 0`: must store plain `*Cmp1Reg` (matches `old ^ C` on bit 4).
    // - `(CVal & 16) != 0`: must match `OP_NOT(*Cmp1Reg)` (matches `old ^ C` on bit 4).
    if (AFNotIdx >= 0) {
      // Already verified `OP_NOT(*Cmp1Reg)` with `(CVal & 16) != 0`.
      const IR::PhysicalRegister NotDest(Ops[AFNotIdx].first);
      for (size_t Idx = static_cast<size_t>(AFNotIdx) + 1; Idx < CondJumpIdx; ++Idx) {
        if (static_cast<ssize_t>(Idx) == AFIdx) continue;
        const auto [N, H] = Ops[Idx];
        const uint8_t NumArgs = IR::GetRAArgs(H->Op);
        for (uint8_t A = 0; A < NumArgs; ++A) {
          if (auto AR = PhysicalRegForValue(IR, H->Args[A]); AR.has_value() && *AR == NotDest) {
            return std::nullopt;
          }
        }
      }
    } else if (AFIdx >= 0) {
      if ((CVal & 16u) != 0u) {
        return std::nullopt;
      }
      const auto* AF = IR.GetOp<IR::IROp_StoreAF>(Ops[AFIdx].first);
      const auto AFR = PhysicalRegForValue(IR, AF->Value);
      if (!AFR.has_value() || *AFR != *Cmp1Reg) {
        return std::nullopt;
      }
    }
    if (PFIdx >= 0) {
      const auto* PF = IR.GetOp<IR::IROp_StorePF>(Ops[PFIdx].first);
      const auto PFR = PhysicalRegForValue(IR, PF->Value);
      if (!PFR.has_value() || *PFR != SubDest) {
        return std::nullopt;
      }
    }
    // Only defer CarryInvert-free or odd/even carry-invertable unsigned/signed compares
    DeferredSelfLoopTail R;
    R.CondJumpIdx = CondJumpIdx;
    R.CompareSize = CH->Size;
    R.Cmp1 = SubSrc1;
    R.Cmp2 = SubSrc2;
    R.EffectiveCond = *EffCond;
    R.IsSubAssign = true;
    R.SubAssignCompareIdx = static_cast<size_t>(CmpIdx);
    R.SubAssignStoreIdx = DirectDst ? static_cast<size_t>(CmpIdx) : static_cast<size_t>(StoreRegIdx);
    R.SubAssignDirectDst = DirectDst;
    R.SubAssignDstReg = *Cmp1Reg;
    R.SubAssignConst = CVal;
    R.SubAssignCarryInvert = CICount;
    R.SubAssignHasPF = (PFIdx >= 0) || DestIsPF;
    R.SubAssignHasAF = (AFIdx >= 0) || (AFNotIdx >= 0);
    R.SubAssignPreserveCF = (RmifIdx >= 0);
    R.RequiresMruSingleLoad = (AllowedMruLoads > 0);
    R.SubAssignWidth = Is32 ? 32u : 64u;
    std::sort(Deferred.begin(), Deferred.end());
    R.SkipIndices = std::move(Deferred);
    for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
      if (Ops[Idx].second->Op != IR::IROps::OP_BEGINBLOCK) {
        R.FirstOpIsGuestOpcode = (Ops[Idx].second->Op == IR::IROps::OP_GUESTOPCODE);
        break;
      }
    }
    return R;
  };

  uint32_t CarryInvertCount = 0;
  thread_local fextl::vector<size_t> CarryInvertIndices;
  CompileScratch::ResetVec(CarryInvertIndices);
  ssize_t StorePFIdx = -1;
  ssize_t StoreAFIdx = -1;
  ssize_t CompareIdx = -1;

  for (ssize_t Idx = static_cast<ssize_t>(CondJumpIdx) - 1; Idx >= 0; --Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (IsIgnorableMeta(Op) || Op == IR::IROps::OP_STOREREGISTER || Op == IR::IROps::OP_COPY ||
        Op == IR::IROps::OP_BFE) {
      continue;
    }
    if (Op == IR::IROps::OP_STORECONTEXT) {
      const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx].first);
      const uint32_t Bytes = ContextAccessBytes(Ops[Idx].second->Size);
      constexpr uint32_t NZCVOff = offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
      const bool OverlapsNZCV = Store->Offset < NZCVOff + sizeof(uint32_t) && Store->Offset + Bytes > NZCVOff;
      if (!ContextAccessOverlapsRawFlags(Store->Offset, Bytes) && !OverlapsNZCV) {
        continue;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CARRYINVERT) {
      ++CarryInvertCount;
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF && StorePFIdx < 0) {
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_STOREAF && StoreAFIdx < 0) {
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_SUBWITHFLAGS || Op == IR::IROps::OP_SUBNZCV) {
      CompareIdx = Idx;
      break;
    }
    return TryMatchSubAssignSelfLoop();
  }
  if (CompareIdx < 0) {
    return TryMatchSubAssignSelfLoop();
  }

  const auto EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, CarryInvertCount);
  if (!EffectiveCond.has_value()) {
    return std::nullopt;
  }

  const auto [CompareNode, CompareHeader] = Ops[CompareIdx];
  if (CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  std::optional<IR::PhysicalRegister> CompareDest;
  if (CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed && Dest.Reg == GuestPFRegister))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else {
    const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  }
  if (Cmp1.IsInvalid() || Cmp2.IsInvalid()) {
    return std::nullopt;
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = CompareIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[ScanIdx].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  ssize_t AfHelperIdx = -1;
  std::optional<IR::PhysicalRegister> AfHelperDest;
  if (StoreAFIdx >= 0) {
    const ssize_t FirstFlagIdx = (StoreAFIdx < CompareIdx) ? StoreAFIdx : CompareIdx;
    ssize_t ScanIdx = FirstFlagIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 &&
        (Ops[ScanIdx].second->Op == IR::IROps::OP_XOR || Ops[ScanIdx].second->Op == IR::IROps::OP_NOT) &&
        Ops[ScanIdx].second->Size <= IR::OpSize::i64Bit) {
      const IR::PhysicalRegister HelperDest(Ops[ScanIdx].first);
      const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first);
      const auto StoreAFValReg = PhysicalRegForValue(IR, StoreAF->Value);
      if (!HelperDest.IsInvalid() &&
          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) &&
          StoreAFValReg.has_value() && *StoreAFValReg == HelperDest) {
        AfHelperIdx = ScanIdx;
        AfHelperDest = HelperDest;
      }
    }
  }

  fextl::vector<size_t> DeferredIndices;
  if (AfHelperIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(AfHelperIdx));
  }
  DeferredIndices.push_back(static_cast<size_t>(CompareIdx));
  if (StoreAFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StoreAFIdx));
  }
  if (StorePFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StorePFIdx));
  }
  for (size_t Idx : CarryInvertIndices) {
    DeferredIndices.push_back(Idx);
  }
  std::sort(DeferredIndices.begin(), DeferredIndices.end());
  const size_t StartIdx = DeferredIndices.front();

  auto IsDeferredIdx = [&](size_t Idx) {
    for (size_t D : DeferredIndices) {
      if (D == Idx) {
        return true;
      }
    }
    return false;
  };

  // Collect all input registers read by deferred ops and fused compare.
  thread_local fextl::vector<IR::PhysicalRegister> DeferredInputRegs;
  CompileScratch::ResetVec(DeferredInputRegs);
  auto AddInputReg = [&](IR::OrderedNodeWrapper Val) {
    if (auto R = PhysicalRegForValue(IR, Val)) {
      DeferredInputRegs.push_back(*R);
    }
  };
  AddInputReg(Cmp1);
  AddInputReg(Cmp2);
  if (AfHelperIdx >= 0) {
    const auto [HNode, HOp] = Ops[AfHelperIdx];
    if (HOp->Op == IR::IROps::OP_XOR) {
      const auto* Xor = IR.GetOp<IR::IROp_Xor>(HNode);
      AddInputReg(Xor->Src1);
      AddInputReg(Xor->Src2);
    } else {
      const auto* Not = IR.GetOp<IR::IROp_Not>(HNode);
      AddInputReg(Not->Src);
    }
  } else if (StoreAFIdx >= 0) {
    AddInputReg(IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first)->Value);
  }
  if (StorePFIdx >= 0) {
    const auto PFVal = IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value;
    const auto PFReg = PhysicalRegForValue(IR, PFVal);
    if (!CompareDest.has_value() || !PFReg.has_value() || *PFReg != *CompareDest) {
      AddInputReg(PFVal);
    }
  }

  thread_local fextl::vector<IR::PhysicalRegister> DeferredWrittenRegs;
  CompileScratch::ResetVec(DeferredWrittenRegs);
  if (CompareDest.has_value()) {
    DeferredWrittenRegs.push_back(*CompareDest);
  }
  if (AfHelperDest.has_value()) {
    DeferredWrittenRegs.push_back(*AfHelperDest);
    const auto Cmp1Reg = PhysicalRegForValue(IR, Cmp1);
    const auto Cmp2Reg = PhysicalRegForValue(IR, Cmp2);
    if ((Cmp1Reg.has_value() && *Cmp1Reg == *AfHelperDest) ||
        (Cmp2Reg.has_value() && *Cmp2Reg == *AfHelperDest)) {
      return std::nullopt;
    }
    if (StorePFIdx >= 0) {
      const auto PFReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value);
      if (PFReg.has_value() && *PFReg == *AfHelperDest) {
        return std::nullopt;
      }
    }
  }

  auto RegInList = [](const fextl::vector<IR::PhysicalRegister>& List, IR::PhysicalRegister Reg) {
    for (const auto& Item : List) {
      if (Item == Reg) {
        return true;
      }
    }
    return false;
  };

  // Verify Cmp1/Cmp2 are not defined/clobbered inside [StartIdx, CompareIdx - 1]
  // and that all non-deferred ops in [StartIdx, CondJumpIdx) have no data hazards.
  for (size_t Idx = StartIdx; Idx < CondJumpIdx; ++Idx) {
    if (IsDeferredIdx(Idx)) {
      continue;
    }
    const auto [Node, Header] = Ops[Idx];
    if (IsIgnorableMeta(Header->Op)) {
      continue;
    }
    IR::OrderedNodeWrapper SrcWrapper {};
    bool HasDstReg = true;
    if (Header->Op == IR::IROps::OP_STOREREGISTER) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(Node)->Value;
    } else if (Header->Op == IR::IROps::OP_STORECONTEXT) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreContext>(Node)->Value;
      HasDstReg = false;
    } else if (Header->Op == IR::IROps::OP_COPY) {
      SrcWrapper = IR.GetOp<IR::IROp_Copy>(Node)->Source;
    } else if (Header->Op == IR::IROps::OP_BFE) {
      SrcWrapper = IR.GetOp<IR::IROp_Bfe>(Node)->Src;
    } else {
      return std::nullopt;
    }
    const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
    if (SrcReg.has_value() && RegInList(DeferredWrittenRegs, *SrcReg)) {
      return TryMatchSubAssignSelfLoop();
    }
    if (HasDstReg) {
      const IR::PhysicalRegister DstReg(Node);
      if (RegInList(DeferredInputRegs, DstReg) || RegInList(DeferredWrittenRegs, DstReg)) {
        return std::nullopt;
      }
    }
  }

  // Verify no instruction in [0, StartIdx - 1] reads or observes guest flags.
  // C3-w178 / Z2 W266: in snapshot mode, reject if a faulting op can observe
  // deferred back-edge NZCV/PF/AF before those flags are unconditionally overwritten.
  constexpr uint8_t kDefNZCV = 1u << 0;
  constexpr uint8_t kDefPF = 1u << 1;
  constexpr uint8_t kDefAF = 1u << 2;
  uint8_t LiveDeferredMask = static_cast<uint8_t>(kDefNZCV | kDefPF | kDefAF);
  for (size_t Idx = 0; Idx < StartIdx; ++Idx) {
    const auto [Node, Header] = Ops[Idx];
    if (GuardSnapshotFaultFlags && LiveDeferredMask != 0 && IsDeferredFlagFaultingOp(Header->Op)) {
      return std::nullopt;
    }
    switch (Header->Op) {
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_NZCVSELECTV:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_CARRYINVERT:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_SETSMALLNZV:
    case IR::IROps::OP_AXFLAG:
    case IR::IROps::OP_PARITY:
    case IR::IROps::OP_SYSCALL:
    case IR::IROps::OP_WASMSYSCALL:
    case IR::IROps::OP_THUNK:
    case IR::IROps::OP_BREAK:
    case IR::IROps::OP_EXITFUNCTION:
    case IR::IROps::OP_CALLBACKRETURN:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
    case IR::IROps::OP_LOADCONTEXTINDEXED:
    case IR::IROps::OP_STORECONTEXTINDEXED:
    case IR::IROps::OP_CONTEXTCLEAR:
      return std::nullopt;
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
        return std::nullopt;
      }
      break;
    }
    case IR::IROps::OP_LOADCONTEXTPAIR: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
        return std::nullopt;
      }
      break;
    }
    case IR::IROps::OP_ADDNZCV:
    case IR::IROps::OP_SUBNZCV:
    case IR::IROps::OP_TESTNZ:
    case IR::IROps::OP_TESTZ:
    case IR::IROps::OP_ANDWITHFLAGS:
    case IR::IROps::OP_SUBWITHFLAGS:
    case IR::IROps::OP_ADDWITHFLAGS:
    case IR::IROps::OP_STORENZCV:
    case IR::IROps::OP_FCMP:
      LiveDeferredMask = static_cast<uint8_t>(LiveDeferredMask & ~kDefNZCV);
      break;
    case IR::IROps::OP_STOREPF:
      LiveDeferredMask = static_cast<uint8_t>(LiveDeferredMask & ~kDefPF);
      break;
    case IR::IROps::OP_STOREAF:
      LiveDeferredMask = static_cast<uint8_t>(LiveDeferredMask & ~kDefAF);
      break;
    default:
      break;
    }
  }

  DeferredSelfLoopTail Result;
  Result.CondJumpIdx = CondJumpIdx;
  Result.CompareSize = CompareHeader->Size;
  Result.Cmp1 = Cmp1;
  Result.Cmp2 = Cmp2;
  Result.EffectiveCond = *EffectiveCond;
  Result.SkipIndices = std::move(DeferredIndices);
  for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
    if (Ops[Idx].second->Op != IR::IROps::OP_BEGINBLOCK) {
      Result.FirstOpIsGuestOpcode = (Ops[Idx].second->Op == IR::IROps::OP_GUESTOPCODE);
      break;
    }
  }
  for (size_t Idx : Result.SkipIndices) {
    Result.ReplayNodes.push_back(Ops[Idx]);
  }
  return Result;
}

enum FlagLiveBits : uint8_t {
  FlagBit_NZCV = 1 << 0,
  FlagBit_PF = 1 << 1,
  FlagBit_AF = 1 << 2,
  FlagBit_All = FlagBit_NZCV | FlagBit_PF | FlagBit_AF,
};

struct DeferredCondJumpTail {
  enum class CompareKind : uint8_t {
    Sub,
    Add,
    Test,
    SubCondSub,
  };
  CompareKind Kind = CompareKind::Sub;
  size_t TriggerIdx {};
  size_t CondJumpIdx {};
  IR::Ref CondJumpNode {};
  IR::Ref CompareNode {nullptr};
  const IR::IROp_Header* CompareOp {nullptr};
  IR::OpSize CompareSize {};
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  IR::CondClass EffectiveCond {};
  IR::OpSize FirstCompareSize {};
  IR::OrderedNodeWrapper FirstCmp1 {};
  IR::OrderedNodeWrapper FirstCmp2 {};
  IR::CondClass GateCond {};
  bool FallbackCondResult {false};
  bool EmitCompareNoFlagsOnDeadNZCV {false};
  uint8_t ReplayMaskOnTrue {0};
  uint8_t ReplayMaskOnFalse {0};
  uint8_t DeferExtRetOnTrue {0};
  uint8_t DeferExtRetOnFalse {0};
  fextl::vector<size_t> SkipIndices;
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> ReplayNodes;

  [[nodiscard]] bool ShouldSkip(size_t Idx) const {
    for (size_t SkipIdx : SkipIndices) {
      if (SkipIdx == Idx) {
        return true;
      }
    }
    return false;
  }
};

template<typename BlockVec>
void ComputeFlagsLiveIn(
  const IR::IRListView& IR, const BlockVec& Blocks, const FastBlockMap& BlockIndexByNode,
  const fextl::vector<int32_t>& InternalExitTarget, std::span<const OpPair> AllOps,
  fextl::vector<uint8_t>& LiveIn,
  const fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>>* ReturnTargetsByBlock = nullptr) {
  const size_t N = Blocks.size();
  struct FlagsLiveScratch {
    fextl::vector<uint8_t> Gen;
    fextl::vector<uint8_t> Kill;
    fextl::vector<uint8_t> FixedLiveOut;
    fextl::vector<std::pair<int32_t, int32_t>> Succs;
    fextl::vector<uint8_t> UseReturnSuccs;
  };
  thread_local FlagsLiveScratch FS;
  // Z2 W564: resize() instead of assign(N, 0) since the Bi loop writes every slot unconditionally.
  auto& Gen = FS.Gen; Gen.resize(N);
  auto& Kill = FS.Kill; Kill.resize(N);
  auto& FixedLiveOut = FS.FixedLiveOut; FixedLiveOut.resize(N);
  auto& Succs = FS.Succs; Succs.resize(N);
  auto& UseReturnSuccs = FS.UseReturnSuccs;
  const bool TrackReturnSuccs = (ReturnTargetsByBlock != nullptr);
  if (TrackReturnSuccs) {
    UseReturnSuccs.resize(N);
  } else {
    UseReturnSuccs.clear();
  }

  auto LookupBlock = [&](IR::OrderedNodeWrapper Target) -> int32_t {
    if (Target.IsInvalid()) {
      return -1;
    }
    return BlockIndexByNode.Find(Target.ID().Value);
  };

  // Z2 W548: L1-resident op metadata table replacing the per-op switch in
  // ComputeFlagsLiveIn (bits 0..2 = ReadMask, bits 3..5 = DefMask, bit 7 = special).
  static constexpr size_t kFlTableSize = 512;
  static constexpr uint8_t kFlSpecial = 0x80u;
  static constexpr auto kFlagsLiveInfo = []() constexpr {
    std::array<uint8_t, kFlTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t V) {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kFlTableSize) T[Idx] = V;
    };
    constexpr uint8_t DefNZCV = static_cast<uint8_t>(FlagBit_NZCV << 3);
    constexpr uint8_t DefPF = static_cast<uint8_t>(FlagBit_PF << 3);
    constexpr uint8_t DefAF = static_cast<uint8_t>(FlagBit_AF << 3);
    for (auto Op : {IR::IROps::OP_JUMP, IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION,
                    IR::IROps::OP_BREAK, IR::IROps::OP_CPUID, IR::IROps::OP_CALLBACKRETURN,
                    IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_THUNK,
                    IR::IROps::OP_LOADCONTEXT, IR::IROps::OP_LOADCONTEXTPAIR}) {
      Set(Op, kFlSpecial);
    }
    for (auto Op : {IR::IROps::OP_MEMSET, IR::IROps::OP_MEMCPY,
                    IR::IROps::OP_WASMREPMEMSET32, IR::IROps::OP_WASMREPMEMCPY32,
                    IR::IROps::OP_RMWHANDLE, IR::IROps::OP_ATOMICSWAP,
                    IR::IROps::OP_ATOMICFETCHADD, IR::IROps::OP_ATOMICFETCHSUB,
                    IR::IROps::OP_ATOMICFETCHAND, IR::IROps::OP_ATOMICFETCHCLR,
                    IR::IROps::OP_ATOMICFETCHOR, IR::IROps::OP_ATOMICFETCHXOR,
                    IR::IROps::OP_ATOMICFETCHNEG, IR::IROps::OP_DIV, IR::IROps::OP_UDIV,
                    IR::IROps::OP_CAS, IR::IROps::OP_CASPAIR,
                    IR::IROps::OP_WASMCHECKALIGNMENT, IR::IROps::OP_WASMCHECKXSTATE,
                    IR::IROps::OP_WASMCHECKX87PENDINGINVALID, IR::IROps::OP_WASMX87WAIT,
                    IR::IROps::OP_WASMCHECKMXCSR, IR::IROps::OP_LOADCONTEXTINDEXED,
                    IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_CONTEXTCLEAR}) {
      Set(Op, FlagBit_All);
    }
    for (auto Op : {IR::IROps::OP_SUBNZCV, IR::IROps::OP_ADDNZCV,
                    IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ,
                    IR::IROps::OP_ANDWITHFLAGS, IR::IROps::OP_SUBWITHFLAGS,
                    IR::IROps::OP_ADDWITHFLAGS, IR::IROps::OP_STORENZCV,
                    IR::IROps::OP_FCMP}) {
      Set(Op, DefNZCV);
    }
    Set(IR::IROps::OP_STOREPF, DefPF);
    Set(IR::IROps::OP_STOREAF, DefAF);
    for (auto Op : {IR::IROps::OP_CARRYINVERT, IR::IROps::OP_ADCNZCV,
                    IR::IROps::OP_SBBNZCV, IR::IROps::OP_ADCWITHFLAGS,
                    IR::IROps::OP_SBBWITHFLAGS, IR::IROps::OP_CONDSUBNZCV,
                    IR::IROps::OP_CONDADDNZCV, IR::IROps::OP_RMIFNZCV,
                    IR::IROps::OP_SETSMALLNZV, IR::IROps::OP_AXFLAG,
                    IR::IROps::OP_CMPPAIRZ}) {
      Set(Op, static_cast<uint8_t>(FlagBit_NZCV | DefNZCV));
    }
    for (auto Op : {IR::IROps::OP_LOADNZCV, IR::IROps::OP_SELECT,
                    IR::IROps::OP_NZCVSELECT, IR::IROps::OP_NZCVSELECTINCREMENT,
                    IR::IROps::OP_NZCVSELECTV, IR::IROps::OP_NEG,
                    IR::IROps::OP_ADC, IR::IROps::OP_SBB,
                    IR::IROps::OP_ADCZERO, IR::IROps::OP_ADCZEROWITHFLAGS,
                    IR::IROps::OP_SHIFTFLAGS, IR::IROps::OP_ROTATEFLAGS}) {
      Set(Op, FlagBit_NZCV);
    }
    Set(IR::IROps::OP_LOADPF, FlagBit_PF);
    Set(IR::IROps::OP_PARITY, FlagBit_PF);
    Set(IR::IROps::OP_LOADAF, FlagBit_AF);
    return T;
  }();

  for (size_t Bi = 0; Bi < N; ++Bi) {
    FixedLiveOut[Bi] = 0;
    Succs[Bi] = {-1, -1};
    if (TrackReturnSuccs) {
      UseReturnSuccs[Bi] = 0;
    }
    const std::span<const OpPair> Ops = AllOps.subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
    uint8_t BlockGen = 0;
    uint8_t BlockKill = 0;
    bool SawTerminator = false;
    for (size_t Rev = Ops.size(); Rev-- > 0;) {
      const auto [Node, Header] = Ops[Rev];
      const uint8_t Info = kFlagsLiveInfo[static_cast<size_t>(Header->Op)];
      if (Info == 0u) {
        continue;
      }
      uint8_t ReadMask = static_cast<uint8_t>(Info & 0x07u);
      uint8_t DefMask = static_cast<uint8_t>((Info >> 3) & 0x07u);
      if (Info & kFlSpecial) {
        ReadMask = 0;
        DefMask = 0;
        switch (Header->Op) {
        case IR::IROps::OP_JUMP: {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
          int32_t Target = LookupBlock(Jump->TargetBlock);
          Succs[Bi] = {Target, -1};
          if (Target < 0) {
            FixedLiveOut[Bi] = FlagBit_All;
          }
          SawTerminator = true;
          break;
        }
        case IR::IROps::OP_CONDJUMP: {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
          int32_t T = LookupBlock(Jump->TrueBlock);
          int32_t F = LookupBlock(Jump->FalseBlock);
          Succs[Bi] = {T, F};
          if (T < 0 || F < 0) {
            FixedLiveOut[Bi] = FlagBit_All;
          }
          if (Jump->FromNZCV) {
            ReadMask = FlagBit_NZCV;
          }
          SawTerminator = true;
          break;
        }
        case IR::IROps::OP_EXITFUNCTION:
          if (InternalExitTarget[Bi] >= 0) {
            Succs[Bi] = {InternalExitTarget[Bi], -1};
          } else if (ReturnTargetsByBlock != nullptr && !(*ReturnTargetsByBlock)[Bi].empty() &&
                     IR.GetOp<IR::IROp_ExitFunction>(Node)->Hint == IR::BranchHint::Return) {
            UseReturnSuccs[Bi] = 1;
          } else {
            FixedLiveOut[Bi] = FlagBit_All;
            ReadMask = FlagBit_All;
          }
          SawTerminator = true;
          break;
        case IR::IROps::OP_BREAK:
        case IR::IROps::OP_CPUID:
        case IR::IROps::OP_CALLBACKRETURN:
        case IR::IROps::OP_SYSCALL:
        case IR::IROps::OP_WASMSYSCALL:
        case IR::IROps::OP_THUNK:
          FixedLiveOut[Bi] = FlagBit_All;
          ReadMask = FlagBit_All;
          SawTerminator = true;
          break;
        case IR::IROps::OP_LOADCONTEXT: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
            ReadMask = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_LOADCONTEXTPAIR: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
            ReadMask = FlagBit_All;
          }
          break;
        }
        default:
          break;
        }
      }
      if (DefMask) {
        BlockGen = static_cast<uint8_t>(BlockGen & ~DefMask);
        BlockKill = static_cast<uint8_t>(BlockKill | DefMask);
      }
      if (ReadMask) {
        BlockGen = static_cast<uint8_t>(BlockGen | ReadMask);
        BlockKill = static_cast<uint8_t>(BlockKill & ~ReadMask);
      }
    }
    if (!SawTerminator) {
      FixedLiveOut[Bi] = FlagBit_All;
    }
    Gen[Bi] = BlockGen;
    Kill[Bi] = BlockKill;
  }

  LiveIn.assign(N, 0);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = N; Bi-- > 0;) {
      uint8_t LiveOut = FixedLiveOut[Bi];
      if (Succs[Bi].first >= 0) {
        LiveOut = static_cast<uint8_t>(LiveOut | LiveIn[Succs[Bi].first]);
      }
      if (Succs[Bi].second >= 0) {
        LiveOut = static_cast<uint8_t>(LiveOut | LiveIn[Succs[Bi].second]);
      }
      if (!UseReturnSuccs.empty() && UseReturnSuccs[Bi]) {
        for (const auto& T : (*ReturnTargetsByBlock)[Bi]) {
          LiveOut = static_cast<uint8_t>(LiveOut | (T.BlockIndex < N ? LiveIn[T.BlockIndex] : FlagBit_All));
        }
      }
      const uint8_t NewIn = static_cast<uint8_t>(Gen[Bi] | (LiveOut & ~Kill[Bi]));
      if (NewIn != LiveIn[Bi]) {
        LiveIn[Bi] = NewIn;
        Changed = true;
      }
    }
  }
}

uint32_t TempGPRBit(IR::PhysicalRegister Reg) noexcept {
  return (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount)
           ? (uint32_t {1} << Reg.Reg)
           : 0u;
}

uint32_t TempGPRMaskForWrapper(const IR::IRListView& IR, IR::OrderedNodeWrapper W) noexcept {
  if (W.IsInvalid()) {
    return 0u;
  }
  if (!W.IsImmediate()) {
    const auto* H = IR.GetOp<IR::IROp_Header>(W);
    if (H->Op == IR::IROps::OP_INLINECONSTANT || H->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return 0u;
    }
  }
  const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
  return TempGPRBit(Reg);
}

// Z2 W535: Shared L1-resident op classification table for TempGPR/Flags liveness.
enum TempGprOpFlag : uint8_t {
  kTgpSkipMarker = 1u << 0,
  kTgpReadExtra = 1u << 1,
  kTgpDefExtra = 1u << 2,
  kTgpTerm = 1u << 3,
};
inline constexpr size_t kTgpTableSize = static_cast<size_t>(IR::IROps::OP_LAST) + 1;
inline constexpr auto kTempGprOpFlags = []() constexpr {
  std::array<uint8_t, kTgpTableSize> T {};
  auto Set = [&](IR::IROps Op, uint8_t F) constexpr {
    const size_t Idx = static_cast<size_t>(Op);
    if (Idx < kTgpTableSize) {
      T[Idx] |= F;
    }
  };
  for (auto Op : {IR::IROps::OP_BEGINBLOCK, IR::IROps::OP_ENDBLOCK,
                  IR::IROps::OP_INVALIDATEFLAGS, IR::IROps::OP_GUESTOPCODE,
                  IR::IROps::OP_INLINECONSTANT, IR::IROps::OP_INLINEENTRYPOINTOFFSET}) {
    Set(Op, kTgpSkipMarker);
  }
  for (auto Op : {IR::IROps::OP_PUSHTWO, IR::IROps::OP_POP, IR::IROps::OP_POPTWO,
                  IR::IROps::OP_LOADMEMPAIR, IR::IROps::OP_STOREMEMPAIR,
                  IR::IROps::OP_STORECONTEXTPAIR}) {
    Set(Op, kTgpReadExtra);
  }
  for (auto Op : {IR::IROps::OP_PUSHTWO, IR::IROps::OP_POP, IR::IROps::OP_POPTWO,
                  IR::IROps::OP_CASPAIR, IR::IROps::OP_LOADMEMPAIR,
                  IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_DIV, IR::IROps::OP_UDIV,
                  IR::IROps::OP_XGETBV, IR::IROps::OP_F64SINCOS, IR::IROps::OP_F80SINCOS}) {
    Set(Op, kTgpDefExtra);
  }
  for (auto Op : {IR::IROps::OP_JUMP, IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION,
                  IR::IROps::OP_BREAK, IR::IROps::OP_CPUID, IR::IROps::OP_CALLBACKRETURN,
                  IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_THUNK}) {
    Set(Op, kTgpTerm);
  }
  return T;
}();
// Z2 W546: Single L1-resident op metadata table replacing out-of-line
// IR::GetRAArgs() and IR::GetHasDest() calls in ReadTempGPRMask/DefTempGPRMask
// (accelerates liveafter_ext, ElideExtLoad, and tempgpr simultaneously).
inline const auto kTempGprMeta = []() {
  std::array<uint8_t, kTgpTableSize> T {};
  for (size_t I = 0; I < static_cast<size_t>(IR::IROps::OP_LAST) && I < kTgpTableSize; ++I) {
    const auto Op = static_cast<IR::IROps>(I);
    const uint8_t Args = static_cast<uint8_t>(std::min<uint8_t>(IR::GetRAArgs(Op), 15u));
    const uint8_t HasD = IR::GetHasDest(Op) ? 0x10u : 0u;
    T[I] = static_cast<uint8_t>(Args | HasD);
  }
  return T;
}();

uint32_t ReadTempGPRMask(const IR::IRListView& IR, IR::Ref Node, const IR::IROp_Header* Header) noexcept {
  uint32_t Mask = 0u;
  const uint8_t NumArgs = static_cast<uint8_t>(kTempGprMeta[static_cast<size_t>(Header->Op)] & 0x0Fu);
  for (uint8_t i = 0; i < NumArgs; ++i) {
    Mask |= TempGPRMaskForWrapper(IR, Header->Args[i]);
  }
  if ((kTempGprOpFlags[static_cast<size_t>(Header->Op)] & kTgpReadExtra) == 0u) {
    return Mask;
  }
  switch (Header->Op) {
  case IR::IROps::OP_PUSHTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PushTwo>(Node)->Addr);
    break;
  case IR::IROps::OP_POP:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_Pop>(Node)->InoutAddr);
    break;
  case IR::IROps::OP_POPTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PopTwo>(Node)->InoutAddr);
    break;
  case IR::IROps::OP_LOADMEMPAIR:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_LoadMemPair>(Node)->Addr);
    break;
  case IR::IROps::OP_STOREMEMPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_StoreMemPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->Addr);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value1);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value2);
    break;
  }
  case IR::IROps::OP_STORECONTEXTPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_StoreContextPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value1);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value2);
    break;
  }
  default:
    break;
  }
  return Mask;
}

uint32_t DefTempGPRMask(const IR::IRListView& IR, IR::Ref Node, const IR::IROp_Header* Header) noexcept {
  uint32_t Mask = 0u;
  if ((kTempGprMeta[static_cast<size_t>(Header->Op)] & 0x10u) != 0u) {
    Mask |= TempGPRBit(IR::PhysicalRegister(Node));
  }
  if ((kTempGprOpFlags[static_cast<size_t>(Header->Op)] & kTgpDefExtra) == 0u) {
    return Mask;
  }
  switch (Header->Op) {
  case IR::IROps::OP_PUSHTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PushTwo>(Node)->Addr);
    break;
  case IR::IROps::OP_POP: {
    const auto* Op = IR.GetOp<IR::IROp_Pop>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->InoutAddr) | TempGPRMaskForWrapper(IR, Op->OutValue);
    break;
  }
  case IR::IROps::OP_POPTWO: {
    const auto* Op = IR.GetOp<IR::IROp_PopTwo>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->InoutAddr) |
            TempGPRMaskForWrapper(IR, Op->OutValue1) |
            TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_CASPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_CASPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutLo) | TempGPRMaskForWrapper(IR, Op->OutHi);
    break;
  }
  case IR::IROps::OP_LOADMEMPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutValue1) | TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_LOADCONTEXTPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutValue1) | TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_DIV: {
    const auto* Op = IR.GetOp<IR::IROp_Div>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutQuotient) | TempGPRMaskForWrapper(IR, Op->OutRemainder);
    break;
  }
  case IR::IROps::OP_UDIV: {
    const auto* Op = IR.GetOp<IR::IROp_UDiv>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutQuotient) | TempGPRMaskForWrapper(IR, Op->OutRemainder);
    break;
  }
  case IR::IROps::OP_XGETBV: {
    const auto* Op = IR.GetOp<IR::IROp_XGetBV>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutEAX) | TempGPRMaskForWrapper(IR, Op->OutEDX);
    break;
  }
  case IR::IROps::OP_F64SINCOS: {
    const auto* Op = IR.GetOp<IR::IROp_F64SINCOS>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutSin) | TempGPRMaskForWrapper(IR, Op->OutCos);
    break;
  }
  case IR::IROps::OP_F80SINCOS: {
    const auto* Op = IR.GetOp<IR::IROp_F80SINCOS>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutSin) | TempGPRMaskForWrapper(IR, Op->OutCos);
    break;
  }
  default:
    break;
  }
  return Mask;
}

template<typename BlockVec, typename DirectJumpTableVec>
void ComputeTempGPRLiveOut(
  const IR::IRListView& IR,
  const BlockVec& Blocks,
  const FastBlockMap& BlockIndexByNode,
  const fextl::vector<int32_t>& InternalExitTarget,
  std::span<const OpPair> AllOps,
  const fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>>& ReturnTargetsByBlock,
  const DirectJumpTableVec& DirectJumpTables,
  fextl::vector<uint32_t>& LiveOut) {
  const size_t N = Blocks.size();
  struct TempGPRLiveScratch {
    fextl::vector<uint32_t> Gen;
    fextl::vector<uint32_t> Kill;
    fextl::vector<uint32_t> FixedLiveOut;
    fextl::vector<std::pair<int32_t, int32_t>> Succs;
    fextl::vector<uint8_t> UseReturnSuccs;
    fextl::vector<uint32_t> LiveIn;
  };
  thread_local TempGPRLiveScratch TS;
  // Z2 W564: resize() instead of assign(N, 0) since the Bi loop writes every slot unconditionally.
  auto& Gen = TS.Gen; Gen.resize(N);
  auto& Kill = TS.Kill; Kill.resize(N);
  auto& FixedLiveOut = TS.FixedLiveOut; FixedLiveOut.resize(N);
  auto& Succs = TS.Succs; Succs.resize(N);
  auto& UseReturnSuccs = TS.UseReturnSuccs; UseReturnSuccs.resize(N);

  auto LookupBlock = [&](IR::OrderedNodeWrapper Target) -> int32_t {
    if (Target.IsInvalid()) {
      return -1;
    }
    return BlockIndexByNode.Find(Target.ID().Value);
  };

  for (size_t Bi = 0; Bi < N; ++Bi) {
    FixedLiveOut[Bi] = 0;
    Succs[Bi] = {-1, -1};
    UseReturnSuccs[Bi] = 0;
    const std::span<const OpPair> Ops = AllOps.subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
    uint32_t BlockGen = 0;
    uint32_t BlockKill = 0;
    bool SawTerminator = false;
    for (size_t Rev = Ops.size(); Rev-- > 0;) {
      const auto [Node, Header] = Ops[Rev];
      const uint8_t TgpF = kTempGprOpFlags[static_cast<size_t>(Header->Op)];
      if (TgpF & kTgpSkipMarker) {
        continue;
      }
      if (TgpF & kTgpTerm) {
      switch (Header->Op) {
      case IR::IROps::OP_JUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
        const int32_t Target = LookupBlock(Jump->TargetBlock);
        Succs[Bi] = {Target, -1};
        if (Target < 0) {
          FixedLiveOut[Bi] = ~0u;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_CONDJUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
        const int32_t T = LookupBlock(Jump->TrueBlock);
        const int32_t F = LookupBlock(Jump->FalseBlock);
        Succs[Bi] = {T, F};
        if (T < 0 || F < 0) {
          FixedLiveOut[Bi] = ~0u;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_EXITFUNCTION:
        if (InternalExitTarget[Bi] >= 0) {
          Succs[Bi] = {InternalExitTarget[Bi], -1};
        } else if (!ReturnTargetsByBlock[Bi].empty() &&
                   IR.GetOp<IR::IROp_ExitFunction>(Node)->Hint == IR::BranchHint::Return) {
          UseReturnSuccs[Bi] = 1;
        }
        SawTerminator = true;
        break;
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_CPUID:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
        SawTerminator = true;
        break;
      default:
        break;
      }
      }
      // Z2 W550: Single fused kTempGprMeta/TgpF lookup instead of calling
      // DefTempGPRMask() and ReadTempGPRMask() separately (avoids 2 redundant
      // table loads + calls per op on the hot tempgpr liveness scan).
      const uint8_t Meta = kTempGprMeta[static_cast<size_t>(Header->Op)];
      uint32_t DefMask = 0u;
      if (Meta & 0x10u) {
        DefMask = TempGPRBit(IR::PhysicalRegister(Node));
      }
      if (TgpF & kTgpDefExtra) {
        DefMask |= DefTempGPRMask(IR, Node, Header);
      }
      uint32_t ReadMask = 0u;
      const uint8_t NumArgs = static_cast<uint8_t>(Meta & 0x0Fu);
      for (uint8_t i = 0; i < NumArgs; ++i) {
        ReadMask |= TempGPRMaskForWrapper(IR, Header->Args[i]);
      }
      if (TgpF & kTgpReadExtra) {
        ReadMask |= ReadTempGPRMask(IR, Node, Header);
      }
      if (DefMask) {
        BlockGen &= ~DefMask;
        BlockKill |= DefMask;
      }
      if (ReadMask) {
        BlockGen |= ReadMask;
        BlockKill &= ~ReadMask;
      }
    }
    if (!SawTerminator || (Bi < DirectJumpTables.size() && DirectJumpTables[Bi].has_value())) {
      FixedLiveOut[Bi] = ~0u;
    }
    Gen[Bi] = BlockGen;
    Kill[Bi] = BlockKill;
  }

  auto& LiveIn = TS.LiveIn; LiveIn.assign(N, 0);
  LiveOut.resize(N);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = N; Bi-- > 0;) {
      uint32_t Out = FixedLiveOut[Bi];
      if (Succs[Bi].first >= 0) {
        Out |= LiveIn[Succs[Bi].first];
      }
      if (Succs[Bi].second >= 0) {
        Out |= LiveIn[Succs[Bi].second];
      }
      if (UseReturnSuccs[Bi]) {
        for (const auto& T : ReturnTargetsByBlock[Bi]) {
          Out |= (T.BlockIndex < N ? LiveIn[T.BlockIndex] : ~0u);
        }
      }
      LiveOut[Bi] = Out;
      const uint32_t NewIn = Gen[Bi] | (Out & ~Kill[Bi]);
      if (NewIn != LiveIn[Bi]) {
        LiveIn[Bi] = NewIn;
        Changed = true;
      }
    }
  }
}

std::optional<DeferredCondJumpTail> MatchDeferredCondJumpTailOps(const IR::IRListView& IR, std::span<const OpPair> Ops) {
  if (Ops.empty()) {
    return std::nullopt;
  }

  ssize_t CondJumpIdx = -1;
  for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (Op == IR::IROps::OP_CONDJUMP) {
      CondJumpIdx = static_cast<ssize_t>(Idx);
      break;
    }
    if (Op == IR::IROps::OP_JUMP || Op == IR::IROps::OP_EXITFUNCTION || Op == IR::IROps::OP_SYSCALL ||
        Op == IR::IROps::OP_WASMSYSCALL || Op == IR::IROps::OP_BREAK || Op == IR::IROps::OP_CPUID ||
        Op == IR::IROps::OP_CALLBACKRETURN) {
      return std::nullopt;
    }
  }
  if (CondJumpIdx <= 0) {
    return std::nullopt;
  }
  const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Ops[CondJumpIdx].first);
  if (!Jump->FromNZCV || Jump->TrueBlock == Jump->FalseBlock) {
    return std::nullopt;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
           Op == IR::IROps::OP_ENDBLOCK || Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
           Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
  };

  ssize_t CompareIdx = -1;
  ssize_t CondSubIdx = -1;
  ssize_t StorePFIdx = -1;
  ssize_t PfHelperIdx = -1;
  ssize_t StoreAFIdx = -1;
  uint32_t CarryInvertCount = 0;
  thread_local fextl::vector<size_t> CarryInvertIndices;
  CompileScratch::ResetVec(CarryInvertIndices);

  for (ssize_t Idx = CondJumpIdx - 1; Idx >= 0; --Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (IsIgnorableMeta(Op) || Op == IR::IROps::OP_STOREREGISTER || Op == IR::IROps::OP_COPY ||
        Op == IR::IROps::OP_BFE) {
      continue;
    }
    if (Op == IR::IROps::OP_STORECONTEXT) {
      const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx].first);
      const uint32_t Bytes = ContextAccessBytes(Ops[Idx].second->Size);
      constexpr uint32_t NZCVOff = offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
      const bool OverlapsNZCV = Store->Offset < NZCVOff + sizeof(uint32_t) && Store->Offset + Bytes > NZCVOff;
      if (!ContextAccessOverlapsRawFlags(Store->Offset, Bytes) && !OverlapsNZCV) {
        continue;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CONDSUBNZCV && CondSubIdx < 0 && CarryInvertCount == 0 && StorePFIdx < 0 && StoreAFIdx < 0) {
      CondSubIdx = Idx;
      continue;
    }
    if (CondSubIdx >= 0) {
      if (Op == IR::IROps::OP_SUBNZCV) {
        CompareIdx = Idx;
        break;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CARRYINVERT) {
      ++CarryInvertCount;
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF && StorePFIdx < 0) {
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_SUB && PfHelperIdx < 0 && CondSubIdx < 0 && CarryInvertCount == 0 &&
        Ops[Idx].second->Size <= IR::OpSize::i64Bit) {
      const IR::PhysicalRegister Dst(Ops[Idx].first);
      if (!Dst.IsInvalid() && Dst.AsRegClass() == IR::RegClass::GPRFixed && Dst.Reg == GuestPFRegister) {
        PfHelperIdx = Idx;
        continue;
      }
    }
    if (Op == IR::IROps::OP_STOREAF && StoreAFIdx < 0) {
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_SUBWITHFLAGS || Op == IR::IROps::OP_SUBNZCV ||
        Op == IR::IROps::OP_ADDWITHFLAGS || Op == IR::IROps::OP_ADDNZCV ||
        Op == IR::IROps::OP_ANDWITHFLAGS || Op == IR::IROps::OP_TESTNZ || Op == IR::IROps::OP_TESTZ) {
      CompareIdx = Idx;
      break;
    }
    return std::nullopt;
  }
  if (CompareIdx < 0) {
    return std::nullopt;
  }
  if (PfHelperIdx >= 0 && Ops[CompareIdx].second->Op != IR::IROps::OP_SUBNZCV) {
    return std::nullopt;
  }

  if (false && CondSubIdx >= 0) {
    const auto [FirstNode, FirstHeader] = Ops[CompareIdx];
    const auto [CondSubNode, CondSubHeader] = Ops[CondSubIdx];
    if (FirstHeader->Op != IR::IROps::OP_SUBNZCV ||
        (FirstHeader->Size != IR::OpSize::i32Bit && FirstHeader->Size != IR::OpSize::i64Bit) ||
        (CondSubHeader->Size != IR::OpSize::i32Bit && CondSubHeader->Size != IR::OpSize::i64Bit)) {
      return std::nullopt;
    }
    const auto* FirstSub = IR.GetOp<IR::IROp_SubNZCV>(FirstNode);
    const auto* CondSub = IR.GetOp<IR::IROp_CondSubNZCV>(CondSubNode);
    const auto GateCond = NormalizeDeferredSelfLoopCond(CondSub->Cond, 0);
    const auto BranchCond = NormalizeDeferredSelfLoopCond(Jump->Cond, 0);
    auto EvalConstNZCVCond = [](IR::CondClass C, uint8_t Nzcv4) -> std::optional<bool> {
      const bool N = ((Nzcv4 >> 3) & 1u) != 0;
      const bool Z = ((Nzcv4 >> 2) & 1u) != 0;
      const bool CBit = ((Nzcv4 >> 1) & 1u) != 0;
      const bool V = (Nzcv4 & 1u) != 0;
      switch (C) {
      case IR::CondClass::EQ: return Z;
      case IR::CondClass::NEQ: return !Z;
      case IR::CondClass::UGE: return CBit;
      case IR::CondClass::ULT: return !CBit;
      case IR::CondClass::UGT: return CBit && !Z;
      case IR::CondClass::ULE: return !CBit || Z;
      case IR::CondClass::MI: return N;
      case IR::CondClass::PL: return !N;
      case IR::CondClass::VS: return V;
      case IR::CondClass::VC: return !V;
      case IR::CondClass::SGE: return N == V;
      case IR::CondClass::SLT: return N != V;
      case IR::CondClass::SGT: return !Z && (N == V);
      case IR::CondClass::SLE: return Z || (N != V);
      case IR::CondClass::AL: return true;
      default: return std::nullopt;
      }
    };
    if (!GateCond.has_value() || !BranchCond.has_value() ||
        FirstSub->Src1.IsInvalid() || FirstSub->Src2.IsInvalid() ||
        CondSub->Src1.IsInvalid() || CondSub->Src2.IsInvalid()) {
      return std::nullopt;
    }
    const auto FallbackResult = EvalConstNZCVCond(*BranchCond, CondSub->FalseNZCV);
    if (!FallbackResult.has_value()) {
      return std::nullopt;
    }
    const auto F1Reg = PhysicalRegForValue(IR, FirstSub->Src1);
    const auto F2Reg = PhysicalRegForValue(IR, FirstSub->Src2);
    const auto S1Reg = PhysicalRegForValue(IR, CondSub->Src1);
    const auto S2Reg = PhysicalRegForValue(IR, CondSub->Src2);
    for (size_t Idx = static_cast<size_t>(CompareIdx) + 1; Idx < static_cast<size_t>(CondJumpIdx); ++Idx) {
      if (Idx == static_cast<size_t>(CondSubIdx)) {
        continue;
      }
      const auto [Node, Header] = Ops[Idx];
      if (IsIgnorableMeta(Header->Op) || Header->Op == IR::IROps::OP_STORECONTEXT) {
        continue;
      }
      if (Header->Op != IR::IROps::OP_STOREREGISTER && Header->Op != IR::IROps::OP_COPY &&
          Header->Op != IR::IROps::OP_BFE) {
        return std::nullopt;
      }
      const IR::PhysicalRegister DstReg(Node);
      if ((F1Reg.has_value() && *F1Reg == DstReg) || (F2Reg.has_value() && *F2Reg == DstReg) ||
          (Idx > static_cast<size_t>(CondSubIdx) &&
           ((S1Reg.has_value() && *S1Reg == DstReg) || (S2Reg.has_value() && *S2Reg == DstReg)))) {
        return std::nullopt;
      }
    }
    DeferredCondJumpTail Result;
    Result.Kind = DeferredCondJumpTail::CompareKind::SubCondSub;
    Result.TriggerIdx = static_cast<size_t>(CondSubIdx);
    Result.CondJumpIdx = static_cast<size_t>(CondJumpIdx);
    Result.CondJumpNode = Ops[CondJumpIdx].first;
    Result.CompareSize = CondSubHeader->Size;
    Result.Cmp1 = CondSub->Src1;
    Result.Cmp2 = CondSub->Src2;
    Result.EffectiveCond = *BranchCond;
    Result.FirstCompareSize = FirstHeader->Size;
    Result.FirstCmp1 = FirstSub->Src1;
    Result.FirstCmp2 = FirstSub->Src2;
    Result.GateCond = *GateCond;
    Result.FallbackCondResult = *FallbackResult;
    Result.SkipIndices = {static_cast<size_t>(CompareIdx), static_cast<size_t>(CondSubIdx)};
    Result.ReplayNodes = {Ops[CompareIdx], Ops[CondSubIdx]};
    return Result;
  }

  const auto [CompareNode, CompareHeader] = Ops[CompareIdx];
  const bool IsTestOp = CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS ||
                        CompareHeader->Op == IR::IROps::OP_TESTNZ ||
                        CompareHeader->Op == IR::IROps::OP_TESTZ;
  const bool IsAddOp = CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS ||
                       CompareHeader->Op == IR::IROps::OP_ADDNZCV;
  if (IsAddOp) {
    if (CarryInvertCount != 0 ||
        (CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit)) {
      return std::nullopt;
    }
  } else if (CompareHeader->Size != IR::OpSize::i8Bit && CompareHeader->Size != IR::OpSize::i16Bit &&
             CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }

  std::optional<IR::CondClass> EffectiveCond;
  if (IsAddOp) {
    switch (Jump->Cond) {
    case IR::CondClass::EQ:
    case IR::CondClass::NEQ:
    case IR::CondClass::MI:
    case IR::CondClass::PL:
    case IR::CondClass::UGE:
    case IR::CondClass::ULT:
    case IR::CondClass::UGT:
    case IR::CondClass::ULE:
      EffectiveCond = Jump->Cond;
      break;
    default:
      break;
    }
  } else if (!IsTestOp) {
    EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, CarryInvertCount);
  } else {
    IR::CondClass TestCond = Jump->Cond;
    switch (TestCond) {
    case IR::CondClass::FLU: TestCond = IR::CondClass::SLT; break;
    case IR::CondClass::FGE: TestCond = IR::CondClass::SGE; break;
    case IR::CondClass::FLEU: TestCond = IR::CondClass::SLE; break;
    case IR::CondClass::FGT: TestCond = IR::CondClass::SGT; break;
    default: break;
    }
    if (CompareHeader->Op == IR::IROps::OP_TESTZ) {
      if (TestCond == IR::CondClass::EQ || TestCond == IR::CondClass::NEQ) {
        EffectiveCond = TestCond;
      }
    } else {
      switch (TestCond) {
      case IR::CondClass::EQ:
      case IR::CondClass::NEQ:
      case IR::CondClass::MI:
      case IR::CondClass::PL:
      case IR::CondClass::SLT:
      case IR::CondClass::SGE:
      case IR::CondClass::SLE:
      case IR::CondClass::SGT:
        EffectiveCond = TestCond;
        break;
      default:
        break;
      }
    }
  }
  if (!EffectiveCond.has_value()) {
    return std::nullopt;
  }

  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  std::optional<IR::PhysicalRegister> CompareDest;
  if (CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed &&
           (Dest.Reg < GuestGPRCount || Dest.Reg == GuestPFRegister)))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_SUBNZCV) {
    const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed &&
           (Dest.Reg < GuestGPRCount || Dest.Reg == GuestPFRegister)))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Add = IR.GetOp<IR::IROp_AddWithFlags>(CompareNode);
    Cmp1 = Add->Src1;
    Cmp2 = Add->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ADDNZCV) {
    const auto* Add = IR.GetOp<IR::IROp_AddNZCV>(CompareNode);
    Cmp1 = Add->Src1;
    Cmp2 = Add->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed && Dest.Reg == GuestPFRegister))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* And = IR.GetOp<IR::IROp_AndWithFlags>(CompareNode);
    Cmp1 = And->Src1;
    Cmp2 = And->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_TESTNZ) {
    const auto* Test = IR.GetOp<IR::IROp_TestNZ>(CompareNode);
    Cmp1 = Test->Src1;
    Cmp2 = Test->Src2;
  } else {
    const auto* Test = IR.GetOp<IR::IROp_TestZ>(CompareNode);
    Cmp1 = Test->Src1;
    Cmp2 = Test->Src2;
  }
  if (Cmp1.IsInvalid() || Cmp2.IsInvalid()) {
    return std::nullopt;
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = CompareIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[ScanIdx].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  ssize_t AfHelperIdx = -1;
  std::optional<IR::PhysicalRegister> AfHelperDest;
  if (StoreAFIdx >= 0) {
    const ssize_t FirstFlagIdx = (StoreAFIdx < CompareIdx) ? StoreAFIdx : CompareIdx;
    ssize_t ScanIdx = FirstFlagIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 &&
        (Ops[ScanIdx].second->Op == IR::IROps::OP_XOR || Ops[ScanIdx].second->Op == IR::IROps::OP_NOT) &&
        Ops[ScanIdx].second->Size <= IR::OpSize::i64Bit) {
      const IR::PhysicalRegister HelperDest(Ops[ScanIdx].first);
      const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first);
      const auto StoreAFValReg = PhysicalRegForValue(IR, StoreAF->Value);
      if (!HelperDest.IsInvalid() &&
          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) &&
          StoreAFValReg.has_value() && *StoreAFValReg == HelperDest) {
        AfHelperIdx = ScanIdx;
        AfHelperDest = HelperDest;
      }
    }
  }

  fextl::vector<size_t> DeferredIndices;
  if (AfHelperIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(AfHelperIdx));
  }
  if (StoreAFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StoreAFIdx));
  }
  DeferredIndices.push_back(static_cast<size_t>(CompareIdx));
  if (PfHelperIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(PfHelperIdx));
  }
  if (StorePFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StorePFIdx));
  }
  for (auto It = CarryInvertIndices.rbegin(); It != CarryInvertIndices.rend(); ++It) {
    DeferredIndices.push_back(*It);
  }
  std::sort(DeferredIndices.begin(), DeferredIndices.end());

  const size_t StartIdx = DeferredIndices.front();
  auto IsDeferredIdx = [&](size_t Idx) {
    for (size_t DIdx : DeferredIndices) {
      if (DIdx == Idx) {
        return true;
      }
    }
    return false;
  };

  const auto Cmp1Reg = PhysicalRegForValue(IR, Cmp1);
  const auto Cmp2Reg = PhysicalRegForValue(IR, Cmp2);
  std::optional<IR::PhysicalRegister> StoreAFValReg;
  if (StoreAFIdx >= 0) {
    StoreAFValReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first)->Value);
  }
  std::optional<IR::PhysicalRegister> StorePFValReg;
  if (StorePFIdx >= 0) {
    StorePFValReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value);
  }
  std::optional<IR::PhysicalRegister> PfHelperSrc1Reg;
  std::optional<IR::PhysicalRegister> PfHelperSrc2Reg;
  if (PfHelperIdx >= 0) {
    const auto* SubPF = IR.GetOp<IR::IROp_Sub>(Ops[PfHelperIdx].first);
    PfHelperSrc1Reg = PhysicalRegForValue(IR, SubPF->Src1);
    PfHelperSrc2Reg = PhysicalRegForValue(IR, SubPF->Src2);
  }

  thread_local fextl::vector<IR::PhysicalRegister> DeferredWrittenRegs;
  CompileScratch::ResetVec(DeferredWrittenRegs);
  if (CompareDest.has_value()) {
    DeferredWrittenRegs.push_back(*CompareDest);
  }
  if (PfHelperIdx >= 0) {
    DeferredWrittenRegs.emplace_back(IR::RegClass::GPRFixed, GuestPFRegister);
  }
  if (AfHelperDest.has_value()) {
    DeferredWrittenRegs.push_back(*AfHelperDest);
    if ((Cmp1Reg.has_value() && *Cmp1Reg == *AfHelperDest) ||
        (Cmp2Reg.has_value() && *Cmp2Reg == *AfHelperDest)) {
      return std::nullopt;
    }
    if ((StorePFValReg.has_value() && *StorePFValReg == *AfHelperDest) ||
        (PfHelperSrc1Reg.has_value() && *PfHelperSrc1Reg == *AfHelperDest) ||
        (PfHelperSrc2Reg.has_value() && *PfHelperSrc2Reg == *AfHelperDest)) {
      return std::nullopt;
    }
  }

  auto RegInList = [](const fextl::vector<IR::PhysicalRegister>& List, IR::PhysicalRegister Reg) {
    for (const auto& Item : List) {
      if (Item == Reg) {
        return true;
      }
    }
    return false;
  };

  for (size_t Idx = StartIdx; Idx < static_cast<size_t>(CondJumpIdx); ++Idx) {
    if (IsDeferredIdx(Idx)) {
      continue;
    }
    const auto [Node, Header] = Ops[Idx];
    if (IsIgnorableMeta(Header->Op)) {
      continue;
    }
    IR::OrderedNodeWrapper SrcWrapper {};
    bool HasDstReg = true;
    if (Header->Op == IR::IROps::OP_STOREREGISTER) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(Node)->Value;
    } else if (Header->Op == IR::IROps::OP_STORECONTEXT) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreContext>(Node)->Value;
      HasDstReg = false;
    } else if (Header->Op == IR::IROps::OP_COPY) {
      SrcWrapper = IR.GetOp<IR::IROp_Copy>(Node)->Source;
    } else if (Header->Op == IR::IROps::OP_BFE) {
      SrcWrapper = IR.GetOp<IR::IROp_Bfe>(Node)->Src;
    } else {
      return std::nullopt;
    }
    const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
    if (SrcReg.has_value() && RegInList(DeferredWrittenRegs, *SrcReg)) {
      const bool AllowCompareDestReadAfterTrigger =
          Idx > static_cast<size_t>(CompareIdx) && CompareDest.has_value() && *SrcReg == *CompareDest;
      if (!AllowCompareDestReadAfterTrigger) {
        return std::nullopt;
      }
    }
    if (HasDstReg) {
      const IR::PhysicalRegister DstReg(Node);
      if (RegInList(DeferredWrittenRegs, DstReg)) {
        return std::nullopt;
      }
      if (Idx < static_cast<size_t>(CompareIdx) &&
          ((Cmp1Reg.has_value() && *Cmp1Reg == DstReg) || (Cmp2Reg.has_value() && *Cmp2Reg == DstReg))) {
        return std::nullopt;
      }
      if (StoreAFIdx >= 0 && Idx < static_cast<size_t>(StoreAFIdx) && StoreAFValReg.has_value() && *StoreAFValReg == DstReg) {
        return std::nullopt;
      }
      if (StorePFIdx >= 0 && Idx < static_cast<size_t>(StorePFIdx) &&
          StorePFValReg.has_value() && *StorePFValReg == DstReg) {
        return std::nullopt;
      }
      if (PfHelperIdx >= 0 && Idx < static_cast<size_t>(PfHelperIdx) &&
          ((PfHelperSrc1Reg.has_value() && *PfHelperSrc1Reg == DstReg) ||
           (PfHelperSrc2Reg.has_value() && *PfHelperSrc2Reg == DstReg))) {
        return std::nullopt;
      }
    }
  }

  DeferredCondJumpTail Result;
  Result.Kind = IsTestOp
                    ? DeferredCondJumpTail::CompareKind::Test
                    : (IsAddOp ? DeferredCondJumpTail::CompareKind::Add : DeferredCondJumpTail::CompareKind::Sub);
  Result.TriggerIdx = static_cast<size_t>(CompareIdx);
  Result.CondJumpIdx = static_cast<size_t>(CondJumpIdx);
  Result.CondJumpNode = Ops[CondJumpIdx].first;
  Result.CompareNode = CompareNode;
  Result.CompareOp = CompareHeader;
  Result.EmitCompareNoFlagsOnDeadNZCV =
      CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS ||
      CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS ||
      CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS;
  Result.CompareSize = CompareHeader->Size;
  Result.Cmp1 = Cmp1;
  Result.Cmp2 = Cmp2;
  Result.EffectiveCond = *EffectiveCond;
  Result.SkipIndices = std::move(DeferredIndices);
  for (size_t Idx : Result.SkipIndices) {
    Result.ReplayNodes.push_back(Ops[Idx]);
  }
  return Result;
}

struct DeferredReturnFlagsPlan {
  size_t AluIdx = 0;
  IR::OrderedNodeWrapper Src1 {};
  IR::OrderedNodeWrapper Src2 {};
  IR::PhysicalRegister DestReg {IR::RegClass::Invalid, 0};
  IR::OpSize AluSize = IR::OpSize::i64Bit;
  LoweringContext::DeferredReturnFlagsState State {};
  fextl::vector<size_t> SkipIndices;

  bool ShouldSkip(size_t Idx) const {
    return std::find(SkipIndices.begin(), SkipIndices.end(), Idx) != SkipIndices.end();
  }
};

std::optional<DeferredReturnFlagsPlan> MatchDeferredReturnFlags(
  const IR::IRListView& IR, IR::Ref BlockNode,
  const fextl::vector<LoweringContext::EntryPointTarget>& ReturnTargets,
  const fextl::vector<uint8_t>& FlagsLiveIn, uint64_t GuestEntry) {
  if (ReturnTargets.empty() || FlagsLiveIn.empty()) {
    return std::nullopt;
  }
  uint8_t InternalRetLive = 0;
  for (const auto& T : ReturnTargets) {
    if (T.BlockIndex >= FlagsLiveIn.size()) {
      return std::nullopt;
    }
    InternalRetLive = static_cast<uint8_t>(InternalRetLive | FlagsLiveIn[T.BlockIndex]);
  }
  if ((InternalRetLive & FlagBit_NZCV) != 0) {
    return std::nullopt;
  }

  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  for (auto [CodeNode, Header] : IR.GetCode(BlockNode)) {
    Ops.emplace_back(CodeNode, Header);
    if (Header->Op == IR::IROps::OP_JUMP || Header->Op == IR::IROps::OP_CONDJUMP ||
        Header->Op == IR::IROps::OP_EXITFUNCTION || Header->Op == IR::IROps::OP_BREAK ||
        Header->Op == IR::IROps::OP_CPUID || Header->Op == IR::IROps::OP_CALLBACKRETURN ||
        Header->Op == IR::IROps::OP_SYSCALL || Header->Op == IR::IROps::OP_WASMSYSCALL) {
      break;
    }
  }
  if (Ops.size() < 2 || Ops.back().second->Op != IR::IROps::OP_EXITFUNCTION) {
    return std::nullopt;
  }
  const size_t ExitIdx = Ops.size() - 1;
  const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(Ops[ExitIdx].first);
  uint64_t ConstRIP = 0;
  if (Exit->Hint != IR::BranchHint::Return || TryGetRIPConstant(IR, Exit->NewRIP, GuestEntry, ConstRIP)) {
    return std::nullopt;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) noexcept {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
           Op == IR::IROps::OP_ENDBLOCK || Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
           Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
  };

  ssize_t AluIdx = -1;
  ssize_t StorePFIdx = -1;
  ssize_t StoreAFIdx = -1;
  thread_local fextl::vector<size_t> CarryInvertIndices;
  CompileScratch::ResetVec(CarryInvertIndices);
  IR::OrderedNodeWrapper Src1 {};
  IR::OrderedNodeWrapper Src2 {};
  IR::PhysicalRegister DestReg {IR::RegClass::Invalid, 0};
  IR::OpSize AluSize = IR::OpSize::i64Bit;
  bool IsSub = false;

  for (ssize_t Idx = static_cast<ssize_t>(ExitIdx) - 1; Idx >= 0; --Idx) {
    const auto [Node, Header] = Ops[static_cast<size_t>(Idx)];
    const auto Op = Header->Op;
    if (Op == IR::IROps::OP_CARRYINVERT) {
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF) {
      if (StorePFIdx >= 0) {
        return std::nullopt;
      }
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_STOREAF) {
      if (StoreAFIdx >= 0) {
        return std::nullopt;
      }
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_ADDWITHFLAGS || Op == IR::IROps::OP_SUBWITHFLAGS) {
      if (Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit) {
        return std::nullopt;
      }
      const IR::PhysicalRegister DReg(Node);
      if (DReg.IsInvalid() ||
          !(DReg.AsRegClass() == IR::RegClass::GPR ||
            (DReg.AsRegClass() == IR::RegClass::GPRFixed && (DReg.Reg == GuestPFRegister || DReg.Reg == GuestAFRegister)))) {
        return std::nullopt;
      }
      if (Op == IR::IROps::OP_ADDWITHFLAGS) {
        const auto* Add = IR.GetOp<IR::IROp_AddWithFlags>(Node);
        Src1 = Add->Src1;
        Src2 = Add->Src2;
      } else {
        const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(Node);
        Src1 = Sub->Src1;
        Src2 = Sub->Src2;
        IsSub = true;
      }
      if (Src1.IsInvalid() || Src2.IsInvalid()) {
        return std::nullopt;
      }
      AluIdx = Idx;
      DestReg = DReg;
      AluSize = Header->Size;
      break;
    }
    switch (Op) {
    case IR::IROps::OP_ADDNZCV:
    case IR::IROps::OP_SUBNZCV:
    case IR::IROps::OP_ANDWITHFLAGS:
    case IR::IROps::OP_TESTNZ:
    case IR::IROps::OP_TESTZ:
    case IR::IROps::OP_STORENZCV:
    case IR::IROps::OP_AXFLAG:
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_NZCVSELECTV:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_SETSMALLNZV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_PARITY:
    case IR::IROps::OP_LOADCONTEXTINDEXED:
    case IR::IROps::OP_STORECONTEXTINDEXED:
    case IR::IROps::OP_CONTEXTCLEAR:
    case IR::IROps::OP_DIV:
    case IR::IROps::OP_UDIV:
    case IR::IROps::OP_ATOMICSWAP:
    case IR::IROps::OP_ATOMICFETCHADD:
    case IR::IROps::OP_ATOMICFETCHSUB:
    case IR::IROps::OP_ATOMICFETCHAND:
    case IR::IROps::OP_ATOMICFETCHCLR:
    case IR::IROps::OP_ATOMICFETCHOR:
    case IR::IROps::OP_ATOMICFETCHXOR:
    case IR::IROps::OP_ATOMICFETCHNEG:
    case IR::IROps::OP_SYSCALL:
    case IR::IROps::OP_WASMSYSCALL:
    case IR::IROps::OP_THUNK:
    case IR::IROps::OP_MEMSET:
    case IR::IROps::OP_MEMCPY:
    case IR::IROps::OP_WASMREPMEMSET32:
    case IR::IROps::OP_WASMREPMEMCPY32:
    case IR::IROps::OP_RMWHANDLE:
    case IR::IROps::OP_BREAK:
    case IR::IROps::OP_CPUID:
    case IR::IROps::OP_CALLBACKRETURN:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
      return std::nullopt;
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
        return std::nullopt;
      }
      break;
    }
    case IR::IROps::OP_LOADCONTEXTPAIR: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
        return std::nullopt;
      }
      break;
    }
    default:
      break;
    }
  }
  if (AluIdx < 0) {
    return std::nullopt;
  }

  auto OverwritesPhysicalReg = [&](size_t Idx, IR::PhysicalRegister Reg) noexcept -> bool {
    const auto [N, H] = Ops[Idx];
    if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
      return false;
    }
    if (!(IR::PhysicalRegister(N) == Reg)) {
      return false;
    }
    if (H->Op == IR::IROps::OP_LOADREGISTER) {
      const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
      if (LR->Class == IR::RegClass::GPR && Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg == LR->Reg) {
        return false;
      }
    }
    return true;
  };

  DeferredReturnFlagsPlan Plan;
  Plan.AluIdx = static_cast<size_t>(AluIdx);
  Plan.Src1 = Src1;
  Plan.Src2 = Src2;
  Plan.DestReg = DestReg;
  Plan.AluSize = AluSize;
  Plan.State.Width = (AluSize == IR::OpSize::i32Bit) ? 32u : 64u;
  Plan.State.IsSub = IsSub;
  Plan.State.ReplayCarryInvert = (CarryInvertIndices.size() & 1u) != 0;
  for (size_t CIdx : CarryInvertIndices) {
    Plan.SkipIndices.push_back(CIdx);
  }

  if (StorePFIdx >= 0 && (InternalRetLive & FlagBit_PF) == 0) {
    const auto* StorePF = IR.GetOp<IR::IROp_StorePF>(Ops[static_cast<size_t>(StorePFIdx)].first);
    bool MatchesAlu = !StorePF->Value.IsInvalid() && !StorePF->Value.IsImmediate() &&
                      StorePF->Value.ID() == IR.WrapNode(Ops[Plan.AluIdx].first).ID();
    if (!MatchesAlu) {
      const auto PFValReg = PhysicalRegForValue(IR, StorePF->Value);
      if (PFValReg.has_value() && *PFValReg == DestReg) {
        MatchesAlu = true;
        for (size_t K = Plan.AluIdx + 1; K < static_cast<size_t>(StorePFIdx); ++K) {
          if (OverwritesPhysicalReg(K, DestReg)) {
            MatchesAlu = false;
            break;
          }
        }
      }
    }
    if (MatchesAlu) {
      Plan.State.ReplayPF = true;
      Plan.SkipIndices.push_back(static_cast<size_t>(StorePFIdx));
    }
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = AluIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[static_cast<size_t>(ScanIdx)].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[static_cast<size_t>(ScanIdx)].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  if (StoreAFIdx >= 0 && (InternalRetLive & FlagBit_AF) == 0) {
    const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[static_cast<size_t>(StoreAFIdx)].first);
    if (!StoreAF->Value.IsInvalid() && !StoreAF->Value.IsImmediate()) {
      const IR::Ref ValNode = IR.GetNode(StoreAF->Value);
      const auto* ValHeader = IR.GetOp<IR::IROp_Header>(StoreAF->Value);
      if (ValNode->GetUses() == 1 && ValHeader->Op == IR::IROps::OP_XOR &&
          (ValHeader->Size == IR::OpSize::i32Bit || ValHeader->Size == IR::OpSize::i64Bit)) {
        ssize_t AfHelperIdx = -1;
        const size_t Lo = StoreAFIdx > 16 ? static_cast<size_t>(StoreAFIdx) - 16 : 0;
        for (size_t Scan = static_cast<size_t>(StoreAFIdx); Scan-- > Lo;) {
          if (Ops[Scan].first == ValNode) {
            AfHelperIdx = static_cast<ssize_t>(Scan);
            break;
          }
        }
        if (AfHelperIdx >= 0) {
          const IR::PhysicalRegister HelperDest(ValNode);
          const auto Src1Reg = PhysicalRegForValue(IR, Src1);
          const auto Src2Reg = PhysicalRegForValue(IR, Src2);
          const bool HelperAliased =
            HelperDest.IsInvalid() ||
            !(HelperDest.AsRegClass() == IR::RegClass::GPR ||
              (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) ||
            (Src1Reg.has_value() && *Src1Reg == HelperDest) ||
            (Src2Reg.has_value() && *Src2Reg == HelperDest);
          if (!HelperAliased) {
            const auto* Xor = IR.GetOp<IR::IROp_Xor>(ValNode);
            auto OperandMatches = [&](IR::OrderedNodeWrapper A, IR::OrderedNodeWrapper B) noexcept -> bool {
              if (A.IsInvalid() || B.IsInvalid()) {
                return false;
              }
              if (A.IsImmediate() || B.IsImmediate()) {
                uint64_t CA = 0;
                uint64_t CB = 0;
                return TryGetIntegerConstant(IR, A, CA) && TryGetIntegerConstant(IR, B, CB) && CA == CB;
              }
              if (A.ID() == B.ID()) {
                return true;
              }
              const auto RA = PhysicalRegForValue(IR, A);
              const auto RB = PhysicalRegForValue(IR, B);
              if (!RA.has_value() || !RB.has_value() || !(*RA == *RB)) {
                return false;
              }
              const size_t MinIdx = std::min(static_cast<size_t>(AfHelperIdx), Plan.AluIdx);
              const size_t MaxIdx = std::max(static_cast<size_t>(AfHelperIdx), Plan.AluIdx);
              for (size_t K = MinIdx + 1; K < MaxIdx; ++K) {
                if (OverwritesPhysicalReg(K, *RA)) {
                  return false;
                }
              }
              return true;
            };
            const bool MatchesOperands =
              (OperandMatches(Xor->Src1, Src1) && OperandMatches(Xor->Src2, Src2)) ||
              (OperandMatches(Xor->Src1, Src2) && OperandMatches(Xor->Src2, Src1));
            if (MatchesOperands) {
              Plan.State.ReplayAF = true;
              Plan.State.AfHelperSize = ValHeader->Size;
              Plan.SkipIndices.push_back(static_cast<size_t>(AfHelperIdx));
              Plan.SkipIndices.push_back(static_cast<size_t>(StoreAFIdx));
            }
          }
        }
      }
    }
  }

  std::sort(Plan.SkipIndices.begin(), Plan.SkipIndices.end());
  return Plan;
}
} // namespace FEXCore::CPU::Wasm64

namespace FEXCore::CPU {
#if defined(WAFEX_SNAPSHOT_COMPILER)
namespace Wasm64 {
void SetActiveRmwSavedFlagsBase(uint32_t LocalBase) noexcept;
void SetActiveRepEntryFlagsBase(uint32_t LocalBase) noexcept;
}
#endif

namespace {
thread_local CompilePhaseProfile* g_compile_phase_profile = nullptr;
} // namespace

CompilePhaseProfile* ActiveCompilePhaseProfile() noexcept {
  return g_compile_phase_profile;
}

void SetCompilePhaseProfile(CompilePhaseProfile* Profile) noexcept {
  g_compile_phase_profile = Profile;
}

Wasm64IRCompileResult CompileWasm64IR(const IR::IRListView& IR, uint64_t Entry, bool CheckTF, std::optional<uint32_t> ThunkImport,
                                      const WasmSystemImports& SystemImports, IR::OpSize GuestAddressSize,
                                      WasmReadOnlyMemoryReader ReadOnlyMemory) {
  using namespace Wasm64;
  auto* PhaseProf = ActiveCompilePhaseProfile();
  const uint64_t ProfT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  const uint64_t ProfPrevIrSetup = PhaseProf ? PhaseProf->IrSetupAndScanNs : 0;
  const uint64_t ProfPrevIrBlkPre = PhaseProf ? PhaseProf->IrBlockPrePassNs : 0;
  uint64_t ProfT1 = ProfT0;
  uint64_t ProfT2 = ProfT0;
  uint64_t ProfT3 = ProfT0;
  uint64_t ProfT4 = ProfT0;
  Require(IR.PostRA(), "Wasm64 JIT requires register-allocated IR");
  Require(GuestAddressSize == IR::OpSize::i32Bit || GuestAddressSize == IR::OpSize::i64Bit,
          "Wasm64 JIT requires a 32-bit or 64-bit guest address size");
  const auto* IRHeader = IR.GetHeader();
  Require(IRHeader != nullptr, "Wasm64 JIT received null IR header");
  const uint32_t ExpectedBlockCount = IRHeader->BlockCount;
  Require(ExpectedBlockCount != 0, "Wasm64 JIT received no IR blocks");

  thread_local CompileScratch Scratch;
  Scratch.BeginCompile();
  auto& Blocks = Scratch.Blocks;
  Blocks.reserve(ExpectedBlockCount);
  FastBlockMap BlockIndexByNode(Scratch);
  ActiveFastBlockMapGuard ActiveMapGuard(&BlockIndexByNode);
  // Z2 W556: Reused directly from CompileScratch (zero extra TLS guards).
  auto& GuestEntries = Scratch.GuestEntries;
  GuestEntries.reserve(ExpectedBlockCount);
  auto& EntryPointTargets = Scratch.EntryPointTargets;
  EntryPointTargets.reserve(ExpectedBlockCount);
  auto& ExtraCodePages = Scratch.ExtraCodePages;
  uint32_t EntryBlockIndex = std::numeric_limits<uint32_t>::max();
  for (auto [Node, Header] : IR.GetBlocks()) {
    (void)Header;
    const auto* Block = IR.GetOp<IR::IROp_CodeBlock>(Node);
    Require(Block != nullptr, "Wasm64 JIT encountered null code block header");
    if (Block->EntryPoint) {
      Require(Block->GuestEntryOffset <= std::numeric_limits<uint64_t>::max() - Entry,
              "Wasm64 guest block entrypoint overflows for offset {}", Block->GuestEntryOffset);
    }
    Require(Blocks.size() < std::numeric_limits<uint32_t>::max(), "Wasm64 IR block count overflows uint32_t");

    const uint32_t Index = static_cast<uint32_t>(Blocks.size());
    const IR::NodeID NodeID = IR.WrapNode(Node).ID();
    const bool Inserted = BlockIndexByNode.Emplace(NodeID.Value, Index);
    Require(Inserted, "Wasm64 IR contains duplicate block node ID {}", NodeID.Value);
    Blocks.push_back({Node, NodeID, Block});

    // This is the same externally callable entry set published by the native
    // JIT. GuestBlockBoundary alone does not make a block a valid entry.
    if (Block->EntryPoint) {
      const uint64_t EntryRIP = Entry + Block->GuestEntryOffset;
      GuestEntries.push_back(EntryRIP);
      EntryPointTargets.push_back({EntryRIP, Index});
      if (Block->GuestEntryOffset == 0) {
        Require(EntryBlockIndex == std::numeric_limits<uint32_t>::max(), "Wasm64 IR contains multiple blocks at the original Compile Entry");
        EntryBlockIndex = Index;
      }
    }
  }
  Require(Blocks.size() == ExpectedBlockCount, "Wasm64 IR block count mismatch: header={}, iterated={}", ExpectedBlockCount, Blocks.size());
  Require(EntryBlockIndex != std::numeric_limits<uint32_t>::max(), "Wasm64 IR has no block at the original Compile Entry");

  // Reorder multi-entrypoint functions around a dominant loop header so the
  // header sits at block 0 and all non-header blocks form a forward DAG.
  if (Blocks.size() >= 3 && Blocks.size() <= 128 && GuestEntries.size() >= 2 && !CheckTF) {
    const size_t N = Blocks.size();
    auto& JumpInDegree = Scratch.JumpInDegree;
    JumpInDegree.assign(N, 0);
    auto& DirectSuccs = Scratch.DirectSuccs;
    DirectSuccs.assign(N, {-1, -1});
    auto& HasIndirectNoneExit = Scratch.HasIndirectNoneExit;
    HasIndirectNoneExit.assign(N, 0);
    bool HasAnySyscall = false;
    for (size_t Bi = 0; Bi < N && !HasAnySyscall; ++Bi) {
      for (auto [CodeNode, IROp] : IR.GetCode(Blocks[Bi].Node)) {
        if (IROp->Op == IR::IROps::OP_SYSCALL || IROp->Op == IR::IROps::OP_WASMSYSCALL) {
          HasAnySyscall = true;
          break;
        }
        if (IROp->Op == IR::IROps::OP_JUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].first = Target;
            ++JumpInDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].first = Target;
            ++JumpInDegree[Target];
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].second = Target;
            ++JumpInDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          if (Exit->Hint == IR::BranchHint::None) {
            HasIndirectNoneExit[Bi] = 1;
          }
          break;
        }
      }
    }
    if (!HasAnySyscall) {
      int32_t BestH = -1;
      uint32_t BestDeg = 1;
      for (size_t Bi = 0; Bi < N; ++Bi) {
        if ((Blocks[Bi].Header->EntryPoint || Blocks[Bi].Header->GuestBlockBoundary) && JumpInDegree[Bi] > BestDeg) {
          BestDeg = JumpInDegree[Bi];
          BestH = static_cast<int32_t>(Bi);
        }
      }
      if (BestH >= 0) {
        const uint32_t H = static_cast<uint32_t>(BestH);
        // Flat CSR adjacency lists in CompileScratch (eliminates N nested heap allocs).
        auto& DagOffsets = Scratch.DagOffsets;
        auto& DagEdges = Scratch.DagEdges;
        auto& DagCursor = Scratch.DagCursor;
        auto& DagInDeg = Scratch.DagInDeg;
        DagOffsets.assign(N + 1, 0);
        DagInDeg.assign(N, 0);
        auto CountDagEdge = [&](uint32_t U, uint32_t V) {
          if (V == H) return;
          ++DagOffsets[U + 1];
          ++DagInDeg[V];
        };
        for (size_t Bi = 0; Bi < N; ++Bi) {
          if (DirectSuccs[Bi].first >= 0) {
            CountDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].first));
          }
          if (DirectSuccs[Bi].second >= 0 && DirectSuccs[Bi].second != DirectSuccs[Bi].first) {
            CountDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].second));
          }
          if (HasIndirectNoneExit[Bi] && EntryPointTargets.size() <= 64) {
            for (const auto& Target : EntryPointTargets) {
              CountDagEdge(static_cast<uint32_t>(Bi), Target.BlockIndex);
            }
          }
        }
        for (size_t Bi = 0; Bi < N; ++Bi) {
          DagOffsets[Bi + 1] += DagOffsets[Bi];
        }
        DagEdges.resize(DagOffsets[N]);
        DagCursor.assign(DagOffsets.begin(), DagOffsets.begin() + N);
        auto WriteDagEdge = [&](uint32_t U, uint32_t V) {
          if (V == H) return;
          DagEdges[DagCursor[U]++] = V;
        };
        for (size_t Bi = 0; Bi < N; ++Bi) {
          if (DirectSuccs[Bi].first >= 0) {
            WriteDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].first));
          }
          if (DirectSuccs[Bi].second >= 0 && DirectSuccs[Bi].second != DirectSuccs[Bi].first) {
            WriteDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].second));
          }
          if (HasIndirectNoneExit[Bi] && EntryPointTargets.size() <= 64) {
            for (const auto& Target : EntryPointTargets) {
              WriteDagEdge(static_cast<uint32_t>(Bi), Target.BlockIndex);
            }
          }
        }
        auto& Sorted = Scratch.DagSorted;
        Sorted.clear();
        Sorted.reserve(N);
        auto& Queue = Scratch.DagQueue;
        Queue.clear();
        Queue.reserve(N);
        auto& Emitted = Scratch.DagEmitted;
        Emitted.assign(N, 0);
        thread_local fextl::vector<uint8_t> DagInQueue;
        if (DagInQueue.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint8_t>().swap(DagInQueue);
        }
        DagInQueue.assign(N, 0);
        Sorted.push_back(H);
        Emitted[H] = 1;
        for (uint32_t Ei = DagOffsets[H]; Ei < DagOffsets[H + 1]; ++Ei) {
          const uint32_t V = DagEdges[Ei];
          if (--DagInDeg[V] == 0 && !Emitted[V]) {
            Queue.push_back(V);
            DagInQueue[V] = 1;
          }
        }
        for (uint32_t Bi = 0; Bi < N; ++Bi) {
          if (!Emitted[Bi] && DagInDeg[Bi] == 0 && !DagInQueue[Bi]) {
            Queue.push_back(Bi);
            DagInQueue[Bi] = 1;
          }
        }
        for (size_t QHead = 0; QHead < Queue.size(); ++QHead) {
          const uint32_t U = Queue[QHead];
          if (Emitted[U]) {
            continue;
          }
          Emitted[U] = 1;
          Sorted.push_back(U);
          for (uint32_t Ei = DagOffsets[U]; Ei < DagOffsets[U + 1]; ++Ei) {
            const uint32_t V = DagEdges[Ei];
            if (--DagInDeg[V] == 0 && !Emitted[V]) {
              Queue.push_back(V);
            }
          }
        }
        if (Sorted.size() == N && Sorted[0] == H) {
          bool Changed = false;
          for (size_t I = 0; I < N; ++I) {
            if (Sorted[I] != I) {
              Changed = true;
              break;
            }
          }
          if (Changed) {
            auto& Reordered = Scratch.ReorderedBlocks;
            Reordered.clear();
            Reordered.reserve(N);
            for (const uint32_t OldIdx : Sorted) {
              Reordered.push_back(Blocks[OldIdx]);
            }
            Blocks.swap(Reordered);
            BlockIndexByNode.Clear();
            EntryPointTargets.clear();
            EntryBlockIndex = std::numeric_limits<uint32_t>::max();
            for (uint32_t Idx = 0; Idx < Blocks.size(); ++Idx) {
              BlockIndexByNode.Emplace(Blocks[Idx].NodeID.Value, Idx);
              if (Blocks[Idx].Header->EntryPoint) {
                const uint64_t EntryRIP = Entry + Blocks[Idx].Header->GuestEntryOffset;
                EntryPointTargets.push_back({EntryRIP, Idx});
                if (Blocks[Idx].Header->GuestEntryOffset == 0) {
                  EntryBlockIndex = Idx;
                }
              }
            }
          }
        }
      }
    }
  }

  // Place small contiguous single-caller callee chains right after their call
  // block (before RetBlock = B + 1) so call, body, and ret become forward jumps.
  if (Blocks.size() >= 3 && Blocks.size() <= 512 && GuestEntries.size() >= 2 && !CheckTF) {
    const size_t N = Blocks.size();
    enum class TermKind : uint8_t { Other, JumpNext, WasmSyscall, Call, Return };
    struct BlockEdgeInfo {
      TermKind Kind {TermKind::Other};
      int32_t CalleeStart {-1};
      int32_t RetBlock {-1};
      std::optional<uint64_t> SyscallNextRIP;
    };
    thread_local fextl::vector<BlockEdgeInfo> Info;
    if (Info.capacity() > CompileScratch::kVecCapLimit) {
      fextl::vector<BlockEdgeInfo>().swap(Info);
    }
    Info.assign(N, BlockEdgeInfo{});
    thread_local fextl::vector<uint32_t> InDegree;
    if (InDegree.capacity() > CompileScratch::kVecCapLimit) {
      fextl::vector<uint32_t>().swap(InDegree);
    }
    InDegree.assign(N, 0);
    if (EntryBlockIndex < N) {
      ++InDegree[EntryBlockIndex];
    }

    auto ResolveEntryTarget = [&](uint64_t RIP) -> int32_t {
      for (const auto& Target : EntryPointTargets) {
        if (Target.GuestRIP == RIP) {
          return static_cast<int32_t>(Target.BlockIndex);
        }
      }
      return -1;
    };

    for (size_t Bi = 0; Bi < N; ++Bi) {
      Scratch.NodeConstVec.clear();
      std::array<std::optional<uint64_t>, 32> RegConst {};
      auto ResolveVal = [&](IR::OrderedNodeWrapper W, uint64_t& Out) -> bool {
        if (TryGetIntegerConstant(IR, W, Out)) {
          return true;
        }
        if (W.IsInvalid() || W.IsImmediate()) {
          return false;
        }
        const uint32_t WId = W.ID().Value;
        for (size_t K = Scratch.NodeConstVec.size(); K-- > 0;) {
          if (Scratch.NodeConstVec[K].first == WId) {
            Out = Scratch.NodeConstVec[K].second;
            return true;
          }
        }
        const auto Phys = IR::PhysicalRegister(IR.GetNode(W));
        if (Phys.AsRegClass() == IR::RegClass::GPR && Phys.Reg < RegConst.size() && RegConst[Phys.Reg].has_value()) {
          Out = *RegConst[Phys.Reg];
          return true;
        }
        return false;
      };

      for (auto [CodeNode, IROp] : IR.GetCode(Blocks[Bi].Node)) {
        const uint32_t NodeID = IR.WrapNode(CodeNode).ID().Value;
        std::optional<uint64_t> DefVal;
        if (IROp->Op == IR::IROps::OP_CONSTANT) {
          DefVal = IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant;
        } else if (IROp->Op == IR::IROps::OP_ENTRYPOINTOFFSET) {
          const auto* EO = IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode);
          if (EO->Offset <= std::numeric_limits<uint64_t>::max() - Entry) {
            DefVal = Entry + EO->Offset;
          }
        } else if (IROp->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          const auto* EO = IR.GetOp<IR::IROp_InlineEntrypointOffset>(CodeNode);
          if (EO->Offset <= std::numeric_limits<uint64_t>::max() - Entry) {
            DefVal = Entry + EO->Offset;
          }
        } else if (IROp->Op == IR::IROps::OP_COPY) {
          uint64_t V = 0;
          if (ResolveVal(IR.GetOp<IR::IROp_Copy>(CodeNode)->Source, V)) {
            DefVal = V;
          }
        } else if (IROp->Op == IR::IROps::OP_STOREREGISTER) {
          uint64_t V = 0;
          if (ResolveVal(IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value, V)) {
            DefVal = V;
          }
        } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          if (Store->Class == IR::RegClass::GPR && IROp->Size == IR::OpSize::i64Bit &&
              Store->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
            uint64_t V = 0;
            if (ResolveVal(Store->Value, V)) {
              Info[Bi].SyscallNextRIP = V;
            }
          }
        }
        if (DefVal.has_value()) {
          Scratch.NodeConstVec.emplace_back(NodeID, *DefVal);
        }
        if (IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER) {
          const auto Phys = IR::PhysicalRegister(CodeNode);
          if (Phys.AsRegClass() == IR::RegClass::GPR && Phys.Reg < RegConst.size()) {
            RegConst[Phys.Reg] = DefVal;
          }
        }

        if (IROp->Op == IR::IROps::OP_JUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
            if (static_cast<size_t>(Target) == Bi + 1) {
              Info[Bi].Kind = TermKind::JumpNext;
            }
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_WASMSYSCALL) {
          Info[Bi].Kind = TermKind::WasmSyscall;
          int32_t NextIdx = -1;
          if (Info[Bi].SyscallNextRIP.has_value() && *Info[Bi].SyscallNextRIP <= std::numeric_limits<uint64_t>::max() - 2) {
            NextIdx = ResolveEntryTarget(*Info[Bi].SyscallNextRIP + 2);
          }
          if (NextIdx < 0 && Bi + 1 < N && Blocks[Bi + 1].Header->EntryPoint) {
            NextIdx = static_cast<int32_t>(Bi + 1);
          }
          if (NextIdx >= 0) {
            ++InDegree[NextIdx];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          uint64_t ConstRIP = 0;
          const bool HasConstRIP = ResolveVal(Exit->NewRIP, ConstRIP);
          const int32_t TargetIdx = HasConstRIP ? ResolveEntryTarget(ConstRIP) : -1;
          if (Exit->Hint == IR::BranchHint::Call) {
            Info[Bi].Kind = TermKind::Call;
            Info[Bi].CalleeStart = TargetIdx;
            if (!Exit->CallReturnBlock.IsInvalid()) {
              if (const int32_t RetTarget = BlockIndexByNode.Find(Exit->CallReturnBlock.ID().Value); RetTarget >= 0) {
                Info[Bi].RetBlock = RetTarget;
              }
            }
            if (Info[Bi].RetBlock < 0 && !Exit->CallReturnAddress.IsInvalid()) {
              uint64_t RetRIP = 0;
              if (ResolveVal(Exit->CallReturnAddress, RetRIP)) {
                Info[Bi].RetBlock = ResolveEntryTarget(RetRIP);
              }
            }
            if (TargetIdx >= 0) {
              ++InDegree[TargetIdx];
            }
            if (Info[Bi].RetBlock >= 0) {
              ++InDegree[Info[Bi].RetBlock];
            }
          } else if (Exit->Hint == IR::BranchHint::Return) {
            Info[Bi].Kind = TermKind::Return;
          } else if (TargetIdx >= 0) {
            ++InDegree[TargetIdx];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_SYSCALL || IROp->Op == IR::IROps::OP_BREAK ||
            IROp->Op == IR::IROps::OP_CPUID || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
          break;
        }
      }
    }

    {
      struct CalleeChain {
        uint32_t Caller;
        uint32_t Start;
        uint32_t End;
      };
      thread_local fextl::vector<CalleeChain> Chains;
      if (Chains.capacity() > CompileScratch::kVecCapLimit) {
        fextl::vector<CalleeChain>().swap(Chains);
      }
      Chains.clear();
      thread_local fextl::vector<uint8_t> Claimed;
      if (Claimed.capacity() > CompileScratch::kVecCapLimit) {
        fextl::vector<uint8_t>().swap(Claimed);
      }
      Claimed.assign(N, 0);
      for (uint32_t B = 0; B < N; ++B) {
        if (Info[B].Kind != TermKind::Call || Info[B].RetBlock != static_cast<int32_t>(B + 1)) {
          continue;
        }
        const int32_t Start = Info[B].CalleeStart;
        if (Start <= static_cast<int32_t>(B + 1) || static_cast<uint32_t>(Start) == EntryBlockIndex ||
            InDegree[Start] != 1 || Claimed[B]) {
          continue;
        }
        uint32_t Cur = static_cast<uint32_t>(Start);
        bool Valid = false;
        while (Cur < N && (Cur - static_cast<uint32_t>(Start)) < 8 && !Claimed[Cur]) {
          if (Cur != static_cast<uint32_t>(Start) && (Cur == EntryBlockIndex || InDegree[Cur] != 1)) {
            break;
          }
          if (Info[Cur].Kind == TermKind::Return) {
            Valid = true;
            break;
          }
          if (Info[Cur].Kind == TermKind::JumpNext) {
            ++Cur;
            continue;
          }
          if (Info[Cur].Kind == TermKind::WasmSyscall && Cur + 1 < N) {
            const uint64_t NextEntryRIP = Entry + Blocks[Cur + 1].Header->GuestEntryOffset;
            const bool MatchesNext =
              (Info[Cur].SyscallNextRIP.has_value() && *Info[Cur].SyscallNextRIP + 2 == NextEntryRIP) ||
              (!Info[Cur].SyscallNextRIP.has_value() && Blocks[Cur + 1].Header->EntryPoint);
            if (MatchesNext) {
              ++Cur;
              continue;
            }
          }
          break;
        }
        if (Valid && Cur < N) {
          bool Overlap = false;
          for (uint32_t k = static_cast<uint32_t>(Start); k <= Cur; ++k) {
            if (Claimed[k]) {
              Overlap = true;
              break;
            }
          }
          if (!Overlap) {
            Claimed[B] = 1;
            for (uint32_t k = static_cast<uint32_t>(Start); k <= Cur; ++k) {
              Claimed[k] = 1;
            }
            Chains.push_back({B, static_cast<uint32_t>(Start), Cur});
          }
        }
      }

      if (!Chains.empty()) {
        thread_local fextl::vector<uint8_t> IsMoved;
        if (IsMoved.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint8_t>().swap(IsMoved);
        }
        IsMoved.assign(N, 0);
        thread_local fextl::vector<int32_t> ChainAfterCaller;
        if (ChainAfterCaller.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<int32_t>().swap(ChainAfterCaller);
        }
        ChainAfterCaller.assign(N, -1);
        for (size_t c = 0; c < Chains.size(); ++c) {
          ChainAfterCaller[Chains[c].Caller] = static_cast<int32_t>(c);
          for (uint32_t k = Chains[c].Start; k <= Chains[c].End; ++k) {
            IsMoved[k] = 1;
          }
        }
        thread_local fextl::vector<uint32_t> Sorted;
        if (Sorted.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(Sorted);
        }
        Sorted.clear();
        Sorted.reserve(N);
        for (uint32_t i = 0; i < N; ++i) {
          if (IsMoved[i]) {
            continue;
          }
          Sorted.push_back(i);
          if (ChainAfterCaller[i] >= 0) {
            const auto& C = Chains[ChainAfterCaller[i]];
            for (uint32_t k = C.Start; k <= C.End; ++k) {
              Sorted.push_back(k);
            }
          }
        }
        if (Sorted.size() == N) {
          auto& Reordered = Scratch.ReorderedBlocks;
          Reordered.clear();
          Reordered.reserve(N);
          for (const uint32_t OldIdx : Sorted) {
            Reordered.push_back(Blocks[OldIdx]);
          }
          Blocks.swap(Reordered);
          BlockIndexByNode.Clear();
          EntryPointTargets.clear();
          EntryBlockIndex = std::numeric_limits<uint32_t>::max();
          for (uint32_t Idx = 0; Idx < Blocks.size(); ++Idx) {
            BlockIndexByNode.Emplace(Blocks[Idx].NodeID.Value, Idx);
            if (Blocks[Idx].Header->EntryPoint) {
              const uint64_t EntryRIP = Entry + Blocks[Idx].Header->GuestEntryOffset;
              EntryPointTargets.push_back({EntryRIP, Idx});
              if (Blocks[Idx].Header->GuestEntryOffset == 0) {
                EntryBlockIndex = Idx;
              }
            }
          }
        }
      }
    }
  }

  const uint64_t GuestEntry = Entry;

  // Local zero is the frame parameter. Size the fixed part once, including
  // the last flag local. Spills are appended below in allocation order.
  using CodeEmitter::ValType;
  constexpr size_t kFixedLocalCount = WasmDeferredCondBoolLocal + 1 - WasmGPRLocalBase;
  thread_local fextl::vector<ValType> Locals;
  if (Locals.size() < kFixedLocalCount || Locals.capacity() > CompileScratch::kVecCapLimit) {
    Locals.assign(kFixedLocalCount, ValType::I64);
    std::fill(Locals.begin() + (WasmFPRLocalBase - WasmGPRLocalBase),
              Locals.begin() + (WasmMemFastAddrLocal - WasmGPRLocalBase), ValType::V128);
    Locals[WasmMemFastVecLocal - WasmGPRLocalBase] = ValType::V128;
    Locals[WasmNZCVLocal - WasmGPRLocalBase] = ValType::I32;
    Locals[WasmMemFastPtr32Local - WasmGPRLocalBase] = ValType::I32;
    Locals[WasmDeferredCondBoolLocal - WasmGPRLocalBase] = ValType::I32;
    std::fill(Locals.begin() + (WasmExtVecLocalBase - WasmGPRLocalBase),
              Locals.begin() + (WasmExtVecLocalBase + GuestExtVecCount - WasmGPRLocalBase), ValType::V128);
  } else {
    Locals.resize(kFixedLocalCount);
  }
  thread_local SpillLocalMap SpillLocals;
  if (!SpillLocals.empty()) {
    SpillLocals.clear();
  }
  uint32_t SHA256LocalBase = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  uint32_t RmwSavedFlagsBase = 0;
  uint32_t RepEntryFlagsBase = 0;
  bool HasRepCmpsOrScasInsn = false;
  uint64_t LastSnapshottedRepRIP = 0;
#endif
  GuestRegisterMask UsedRegisters {0u, false, false, false, 0u};
  GuestRegisterMask DirtyRegisters {0u, false, false, false, 0u};
  auto MarkPhysicalRegisterInto = [](GuestRegisterMask& Mask, IR::PhysicalRegister Register) {
    if (Register.AsRegClass() == IR::RegClass::GPRFixed) {
      if (Register.Reg < GuestGPRCount) {
        Mask.GPRMask |= (1u << Register.Reg);
      } else if (Register.Reg == GuestPFRegister) {
        Mask.PF = true;
      } else if (Register.Reg == GuestAFRegister) {
        Mask.AF = true;
      }
    } else if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
      if (Register.Reg < XMMRegisterCount) {
        Mask.XMMMask |= (1u << Register.Reg);
      }
    }
  };
  auto MarkPhysicalRegister = [&](IR::PhysicalRegister Register) {
    MarkPhysicalRegisterInto(UsedRegisters, Register);
  };
  auto MarkDirtyPhysicalRegister = [&](IR::PhysicalRegister Register) {
    MarkPhysicalRegisterInto(UsedRegisters, Register);
    MarkPhysicalRegisterInto(DirtyRegisters, Register);
  };
  auto MarkContextOverlapInto = [](GuestRegisterMask& Mask, uint32_t Offset, uint64_t Bytes) {
    const uint64_t Start = Offset;
    const uint64_t End = Start + Bytes;
    constexpr uint64_t GPRStart = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
    for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
      const uint64_t RegStart = GPRStart + Register * sizeof(uint64_t);
      if (Start < RegStart + sizeof(uint64_t) && RegStart < End) {
        Mask.GPRMask |= (1u << Register);
      }
    }
    constexpr uint64_t PFStart = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    constexpr uint64_t AFStart = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    constexpr uint64_t NZCVStart = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    if ((Start < PFStart + sizeof(uint32_t) && PFStart < End) ||
        (Start < AFStart + sizeof(uint32_t) && AFStart < End)) {
      Mask.PF = true;
      Mask.AF = true;
    }
    if (Start < NZCVStart + sizeof(uint32_t) && NZCVStart < End) {
      Mask.NZCV = true;
    }
    constexpr uint64_t XMMStart = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    for (uint32_t Register = 0; Register < XMMRegisterCount; ++Register) {
      const uint64_t RegStart = XMMStart + Register * VectorRegisterBytes;
      if (Start < RegStart + VectorRegisterBytes && RegStart < End) {
        Mask.XMMMask |= (1u << Register);
      }
    }
  };
  bool WritesCsIdx = false;
  bool ReadPF = false;
  bool ReadAF = false;
  bool HasSyscallOrThunk = false;
  uint32_t StorePFCount = 0;
  uint32_t StoreAFCount = 0;
  auto MarkContextOverlap = [&](uint32_t Offset, uint64_t Bytes, bool IsStore) {
    constexpr uint64_t PFStart = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    constexpr uint64_t AFStart = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    if (static_cast<uint64_t>(Offset) < PFStart + sizeof(uint32_t) && PFStart < static_cast<uint64_t>(Offset) + Bytes) {
      ReadPF = true;
    }
    if (static_cast<uint64_t>(Offset) < AFStart + sizeof(uint32_t) && AFStart < static_cast<uint64_t>(Offset) + Bytes) {
      ReadAF = true;
    }
    MarkContextOverlapInto(UsedRegisters, Offset, Bytes);
    if (IsStore) {
      MarkContextOverlapInto(DirtyRegisters, Offset, Bytes);
      constexpr uint64_t CsStart = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);
      if (Offset < CsStart + sizeof(uint16_t) && CsStart < static_cast<uint64_t>(Offset) + Bytes) {
        WritesCsIdx = true;
      }
    }
  };
  auto MarkDirtyWrapper = [&](IR::OrderedNodeWrapper Wrapper) {
    if (Wrapper.IsInvalid()) {
      return;
    }
    if (Wrapper.IsImmediate()) {
      MarkDirtyPhysicalRegister(IR::PhysicalRegister(Wrapper));
    } else {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Wrapper);
      if (Header->Op != IR::IROps::OP_INLINECONSTANT && Header->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(IR.GetNode(Wrapper)));
      }
    }
  };
  // Z2 W534: Single L1-resident compile-time property table replacing 5 separate
  // switch/if-chain classifications (IsNonMemoryOp 88 cases, HasSSEFloatFastPathOp
  // 37 clauses, HasSyscallOrThunk 6 clauses, WritesMXCSR 10 clauses,
  // HasComplexExitOrString 10 clauses, IsBlockTerminator 8 clauses).
  enum PreScanOpFlag : uint8_t {
    kOpNonMemory = 1u << 0,
    kOpSSEFloatFast = 1u << 1,
    kOpSyscallOrThunk = 1u << 2,
    kOpWritesMXCSR = 1u << 3,
    kOpComplexExitOrStr = 1u << 4,
    kOpBreakTerm = 1u << 5,
    kOpFastIgnore = 1u << 6,
    kOpAnySideFlag = kOpSSEFloatFast | kOpSyscallOrThunk | kOpWritesMXCSR | kOpComplexExitOrStr,
  };
  static constexpr size_t kPreScanOpTableSize = static_cast<size_t>(IR::IROps::OP_LAST) + 1;
  static constexpr auto kPreScanOpFlags = []() constexpr {
    std::array<uint8_t, kPreScanOpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t Flag) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kPreScanOpTableSize) {
        T[Idx] |= Flag;
      }
    };
    const IR::IROps NonMemOps[] = {
      IR::IROps::OP_BEGINBLOCK, IR::IROps::OP_ENDBLOCK, IR::IROps::OP_CODEBLOCK,
      IR::IROps::OP_GUESTOPCODE, IR::IROps::OP_INVALIDATEFLAGS, IR::IROps::OP_JUMP,
      IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION, IR::IROps::OP_LOADCONTEXT,
      IR::IROps::OP_STORECONTEXT, IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_STORECONTEXTPAIR,
      IR::IROps::OP_SPILLREGISTER, IR::IROps::OP_FILLREGISTER, IR::IROps::OP_CONSTANT,
      IR::IROps::OP_INLINECONSTANT, IR::IROps::OP_INLINEENTRYPOINTOFFSET, IR::IROps::OP_ENTRYPOINTOFFSET,
      IR::IROps::OP_COPY, IR::IROps::OP_LOADREGISTER, IR::IROps::OP_STOREREGISTER,
      IR::IROps::OP_LOADPF, IR::IROps::OP_STOREPF, IR::IROps::OP_LOADAF,
      IR::IROps::OP_STOREAF, IR::IROps::OP_LOADNZCV, IR::IROps::OP_STORENZCV,
      IR::IROps::OP_ADD, IR::IROps::OP_SUB, IR::IROps::OP_ADDWITHFLAGS,
      IR::IROps::OP_SUBWITHFLAGS, IR::IROps::OP_ADDNZCV, IR::IROps::OP_SUBNZCV,
      IR::IROps::OP_ADDSHIFT, IR::IROps::OP_SUBSHIFT, IR::IROps::OP_AND,
      IR::IROps::OP_OR, IR::IROps::OP_XOR, IR::IROps::OP_ANDN,
      IR::IROps::OP_ANDWITHFLAGS, IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ,
      IR::IROps::OP_LSHL, IR::IROps::OP_LSHR, IR::IROps::OP_ASHR,
      IR::IROps::OP_ROR, IR::IROps::OP_NEG, IR::IROps::OP_NOT,
      IR::IROps::OP_MUL, IR::IROps::OP_UMUL, IR::IROps::OP_WASMMADD,
      IR::IROps::OP_WASMADDRSCALEADD, IR::IROps::OP_WASMBITFIELDANDSHIFT, IR::IROps::OP_WASMROTXOR,
      IR::IROps::OP_WASMXORMUL, IR::IROps::OP_WASMMASKALU, IR::IROps::OP_WASMSHIFTALU,
      IR::IROps::OP_WASMBITSELECT, IR::IROps::OP_WASMEXTENDALU, IR::IROps::OP_WASMMINMAX,
      IR::IROps::OP_WASMABS, IR::IROps::OP_WASMTHREEWAYCMP, IR::IROps::OP_BFE,
      IR::IROps::OP_SBFE, IR::IROps::OP_BFI, IR::IROps::OP_SELECT,
      IR::IROps::OP_NZCVSELECT, IR::IROps::OP_ADC, IR::IROps::OP_SBB,
      IR::IROps::OP_ADCZERO, IR::IROps::OP_ADCWITHFLAGS, IR::IROps::OP_SBBWITHFLAGS,
      IR::IROps::OP_ADCZEROWITHFLAGS, IR::IROps::OP_ADCNZCV, IR::IROps::OP_SBBNZCV,
      IR::IROps::OP_CARRYINVERT, IR::IROps::OP_RMIFNZCV, IR::IROps::OP_SETSMALLNZV,
      IR::IROps::OP_SHIFTFLAGS, IR::IROps::OP_ROTATEFLAGS, IR::IROps::OP_CONDADDNZCV,
      IR::IROps::OP_CONDSUBNZCV, IR::IROps::OP_CMPPAIRZ, IR::IROps::OP_NZCVSELECTINCREMENT,
      IR::IROps::OP_NZCVSELECTV, IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL,
    };
    for (auto Op : NonMemOps) Set(Op, kOpNonMemory);

    const IR::IROps SseFloatOps[] = {
      IR::IROps::OP_VFADDSCALARINSERT, IR::IROps::OP_VFSUBSCALARINSERT, IR::IROps::OP_WASMFLOATMULADD,
      IR::IROps::OP_VFMULSCALARINSERT, IR::IROps::OP_VFDIVSCALARINSERT, IR::IROps::OP_VFSQRTSCALARINSERT,
      IR::IROps::OP_VFADD, IR::IROps::OP_VFSUB, IR::IROps::OP_VFMUL,
      IR::IROps::OP_WASMVECTORFLOATMULADD, IR::IROps::OP_VFDIV, IR::IROps::OP_VFSQRT,
      IR::IROps::OP_VFMIN, IR::IROps::OP_VFMAX, IR::IROps::OP_VFCMPEQ,
      IR::IROps::OP_VFCMPNEQ, IR::IROps::OP_VFCMPLT, IR::IROps::OP_VFCMPGT,
      IR::IROps::OP_VFCMPLE, IR::IROps::OP_VFCMPORD, IR::IROps::OP_VFCMPUNO,
      IR::IROps::OP_VECTOR_STOF, IR::IROps::OP_FCMP, IR::IROps::OP_VFMINSCALARINSERT,
      IR::IROps::OP_VFMAXSCALARINSERT, IR::IROps::OP_VFCMPSCALARINSERT, IR::IROps::OP_VECTOR_FTOF,
      IR::IROps::OP_VFTOFSCALARINSERT, IR::IROps::OP_FLOAT_FTOF, IR::IROps::OP_VECTOR_FTOI,
      IR::IROps::OP_VFTOISCALARINSERT, IR::IROps::OP_VSTOFGPRINSERT, IR::IROps::OP_FLOAT_TOGPR_ZS,
      IR::IROps::OP_FLOAT_TOGPR_S, IR::IROps::OP_VFADDP, IR::IROps::OP_VFADDV,
      IR::IROps::OP_VECTOR_FTOS, IR::IROps::OP_VECTOR_FTOZS, IR::IROps::OP_VECTOR_F64TOI32,
    };
    for (auto Op : SseFloatOps) Set(Op, kOpSSEFloatFast);

    const IR::IROps SysThunkOps[] = {
      IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_CONTEXTCLEAR, IR::IROps::OP_THUNK,
      IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_CALLBACKRETURN,
    };
    for (auto Op : SysThunkOps) Set(Op, kOpSyscallOrThunk);

    const IR::IROps MxcsrOps[] = {
      IR::IROps::OP_SETROUNDINGMODE, IR::IROps::OP_PUSHROUNDINGMODE, IR::IROps::OP_POPROUNDINGMODE,
      IR::IROps::OP_WASMCHECKMXCSR, IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_CONTEXTCLEAR,
      IR::IROps::OP_THUNK, IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL,
      IR::IROps::OP_CALLBACKRETURN,
    };
    for (auto Op : MxcsrOps) Set(Op, kOpWritesMXCSR);

    const IR::IROps ComplexExitOps[] = {
      IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_THUNK,
      IR::IROps::OP_MEMCPY, IR::IROps::OP_MEMSET, IR::IROps::OP_WASMREPMEMCPY32,
      IR::IROps::OP_WASMREPMEMSET32, IR::IROps::OP_BREAK, IR::IROps::OP_CPUID,
      IR::IROps::OP_CALLBACKRETURN,
    };
    for (auto Op : ComplexExitOps) Set(Op, kOpComplexExitOrStr);

    const IR::IROps BreakTermOps[] = {
      IR::IROps::OP_JUMP, IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION,
      IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_BREAK,
      IR::IROps::OP_CPUID, IR::IROps::OP_CALLBACKRETURN,
    };
    for (auto Op : BreakTermOps) Set(Op, kOpBreakTerm);

    // Zero dest, zero RA args, non-memory, no side-effect flags, no BlockArm64Sp effect.
    const IR::IROps FastIgnoreOps[] = {
      IR::IROps::OP_BEGINBLOCK, IR::IROps::OP_ENDBLOCK, IR::IROps::OP_INVALIDATEFLAGS,
      IR::IROps::OP_INLINECONSTANT, IR::IROps::OP_INLINEENTRYPOINTOFFSET,
    };
    for (auto Op : FastIgnoreOps) Set(Op, kOpFastIgnore);
    return T;
  }();
  struct PreScanConstTracker {
    const IR::IRListView& IR;
    uint64_t Entry;
    static_assert(Wasm64AllocatedGPRCount <= 32 && Wasm64FixedGPRCount <= 32);
    uint32_t KnownGPRMask = 0;
    uint32_t KnownFixedMask = 0;
    std::array<uint64_t, Wasm64AllocatedGPRCount> KnownGPR {};
    std::array<uint64_t, Wasm64FixedGPRCount> KnownFixed {};
    std::optional<uint64_t> LastConstantRIP;

    void Reset() noexcept {
      KnownGPRMask = 0;
      KnownFixedMask = 0;
      LastConstantRIP.reset();
    }

    bool HasKnownFixed(uint32_t Reg, uint64_t& Out) const noexcept {
      if (Reg < Wasm64FixedGPRCount && (KnownFixedMask & (1u << Reg)) != 0u) {
        Out = KnownFixed[Reg];
        return true;
      }
      return false;
    }

    bool Resolve(IR::OrderedNodeWrapper Value, uint64_t& Out) const {
      if (TryGetRIPConstant(IR, Value, Entry, Out)) {
        return true;
      }
      if (Value.IsInvalid()) {
        return false;
      }
      const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount &&
          (KnownGPRMask & (1u << Reg.Reg)) != 0u) {
        Out = KnownGPR[Reg.Reg];
        return true;
      }
      if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount &&
          (KnownFixedMask & (1u << Reg.Reg)) != 0u) {
        Out = KnownFixed[Reg.Reg];
        return true;
      }
      return false;
    }

    void ClearReg(IR::PhysicalRegister Reg) noexcept {
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
        KnownGPRMask &= ~(1u << Reg.Reg);
      } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
        KnownFixedMask &= ~(1u << Reg.Reg);
      }
    }

    void ClearWrapper(IR::OrderedNodeWrapper Wrapper) {
      if (Wrapper.IsInvalid()) {
        return;
      }
      if (Wrapper.IsImmediate()) {
        ClearReg(IR::PhysicalRegister(Wrapper));
      } else {
        const auto* Header = IR.GetOp<IR::IROp_Header>(Wrapper);
        if (Header->Op != IR::IROps::OP_INLINECONSTANT && Header->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          ClearReg(IR::PhysicalRegister(IR.GetNode(Wrapper)));
        }
      }
    }

    void SetDest(IR::Ref CodeNode, uint64_t Value) noexcept {
      const IR::PhysicalRegister Reg(CodeNode);
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
        KnownGPR[Reg.Reg] = Value;
        KnownGPRMask |= (1u << Reg.Reg);
      } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
        KnownFixed[Reg.Reg] = Value;
        KnownFixedMask |= (1u << Reg.Reg);
      }
    }

    void Observe(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
      ObserveWithHasDest(CodeNode, IROp, (kTempGprMeta[static_cast<size_t>(IROp->Op)] & 0x10u) != 0u);
    }

    void ObserveWithHasDest(IR::Ref CodeNode, const IR::IROp_Header* IROp, bool HasDest) {
      if (HasDest && (KnownGPRMask | KnownFixedMask) != 0u) {
        ClearReg(IR::PhysicalRegister(CodeNode));
      }
      // Z2 W547: L1-resident op filter skipping the 19-case switch on non-tracking ops.
      static constexpr auto kConstObserveOp = []() constexpr {
        std::array<uint8_t, kTgpTableSize> T {};
        for (auto Op : {IR::IROps::OP_STOREREGISTER, IR::IROps::OP_PUSHTWO, IR::IROps::OP_POP,
                        IR::IROps::OP_POPTWO, IR::IROps::OP_CASPAIR, IR::IROps::OP_LOADMEMPAIR,
                        IR::IROps::OP_DIV, IR::IROps::OP_UDIV, IR::IROps::OP_CPUID,
                        IR::IROps::OP_XGETBV, IR::IROps::OP_MEMCPY, IR::IROps::OP_WASMREPMEMCPY32,
                        IR::IROps::OP_MEMSET, IR::IROps::OP_WASMREPMEMSET32,
                        IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_LOADCONTEXTINDEXED,
                        IR::IROps::OP_CONTEXTCLEAR, IR::IROps::OP_THUNK, IR::IROps::OP_CONSTANT,
                        IR::IROps::OP_ENTRYPOINTOFFSET, IR::IROps::OP_COPY,
                        IR::IROps::OP_STORECONTEXT}) {
          const size_t Idx = static_cast<size_t>(Op);
          if (Idx < kTgpTableSize) T[Idx] = 1u;
        }
        return T;
      }();
      if (!kConstObserveOp[static_cast<size_t>(IROp->Op)]) {
        return;
      }
      switch (IROp->Op) {
      case IR::IROps::OP_STOREREGISTER:
        if ((KnownGPRMask | KnownFixedMask) != 0u) {
          ClearReg(IR::PhysicalRegister(CodeNode));
        }
        break;
      case IR::IROps::OP_PUSHTWO:
        ClearWrapper(IR.GetOp<IR::IROp_PushTwo>(CodeNode)->Addr);
        break;
      case IR::IROps::OP_POP: {
        const auto* Op = IR.GetOp<IR::IROp_Pop>(CodeNode);
        ClearWrapper(Op->InoutAddr);
        ClearWrapper(Op->OutValue);
        break;
      }
      case IR::IROps::OP_POPTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
        ClearWrapper(Op->InoutAddr);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_CASPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_CASPair>(CodeNode);
        ClearWrapper(Op->OutLo);
        ClearWrapper(Op->OutHi);
        break;
      }
      case IR::IROps::OP_LOADMEMPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_DIV: {
        const auto* Op = IR.GetOp<IR::IROp_Div>(CodeNode);
        ClearWrapper(Op->OutQuotient);
        ClearWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_UDIV: {
        const auto* Op = IR.GetOp<IR::IROp_UDiv>(CodeNode);
        ClearWrapper(Op->OutQuotient);
        ClearWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_CPUID: {
        Reset();
        break;
      }
      case IR::IROps::OP_XGETBV: {
        const auto* Op = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
        ClearWrapper(Op->OutEAX);
        ClearWrapper(Op->OutEDX);
        break;
      }
      case IR::IROps::OP_MEMCPY: {
        const auto* Op = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
        ClearWrapper(Op->OutDstAddress);
        ClearWrapper(Op->OutSrcAddress);
        KnownFixedMask &= ~((1u << FEXCore::X86State::REG_RCX) |
                            (1u << FEXCore::X86State::REG_RSI) |
                            (1u << FEXCore::X86State::REG_RDI));
        break;
      }
      case IR::IROps::OP_WASMREPMEMCPY32: {
        const auto* Op = IR.GetOp<IR::IROp_WasmRepMemCpy32>(CodeNode);
        ClearWrapper(Op->OutDstAddress);
        ClearWrapper(Op->OutSrcAddress);
        KnownFixedMask &= ~((1u << FEXCore::X86State::REG_RCX) |
                            (1u << FEXCore::X86State::REG_RSI) |
                            (1u << FEXCore::X86State::REG_RDI));
        break;
      }
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_WASMREPMEMSET32:
        KnownFixedMask &= ~((1u << FEXCore::X86State::REG_RCX) |
                            (1u << FEXCore::X86State::REG_RDI));
        break;
      case IR::IROps::OP_LOADCONTEXTPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
      case IR::IROps::OP_THUNK:
        Reset();
        break;
      case IR::IROps::OP_CONSTANT:
        SetDest(CodeNode, IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant);
        break;
      case IR::IROps::OP_ENTRYPOINTOFFSET:
        SetDest(CodeNode, Entry + IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode)->Offset);
        break;
      case IR::IROps::OP_COPY: {
        const auto* Op = IR.GetOp<IR::IROp_Copy>(CodeNode);
        uint64_t Val = 0;
        if (Resolve(Op->Source, Val)) {
          SetDest(CodeNode, Val);
        }
        break;
      }
      case IR::IROps::OP_STORECONTEXT: {
        const auto* Op = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
        if (Op->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
          uint64_t Val = 0;
          if (Resolve(Op->Value, Val)) {
            LastConstantRIP = Val;
          } else {
            LastConstantRIP.reset();
          }
        }
        break;
      }
      default:
        break;
      }
    }
  };
  PreScanConstTracker ConstTracker {IR, Entry};

  bool HasPotentialGuestMem = false;
  bool HasPotentialGuestStore = false;
  bool HasDecodedSyscall = false;
  bool HasInlineableSyscall = false;
  bool HasStringMemOp = false;
  bool WritesSystemFlags = false;
  bool HasSSEFloatFastPathOp = false;
  bool WritesMXCSR = false;
  bool HasUnexpectedMaterializeOp = false;
  if (PhaseProf) {
    ProfT1 = PhaseProfileNowNs();
    PhaseProf->IrBlocksReorderNs += ProfT1 - ProfT0;
  }
  uint32_t StackPageOpCount = 0;
  bool EntryBlockHasStackPageOp = false;
  uint32_t Arm64StackPageOpCount = 0;
  bool EntryBlockHasArm64StackPageOp = false;
  std::array<bool, 64> BlockArm64Sp {};
  bool BlockArm64SpDirty = false;
  constexpr uint32_t Flags8Offset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[8]);
  constexpr uint32_t MXCSRStateOffset = offsetof(FEXCore::Core::CPUState, mxcsr);
  auto& NeedsLoopBudgetCheck = Scratch.NeedsLoopBudgetCheck;
  NeedsLoopBudgetCheck.assign(Blocks.size(), 0);
  bool HasExplicitLoopBackEdge = false;
  bool HasReturnExit = false;
  bool AnyBlockHasComplexExit = false;
  bool HasExternalBackwardLoopEdge = false;
  uint32_t DistinctFastMemKindMask = 0;
  std::array<uint16_t, 10> FastMemKindUseCount {};
  auto RecordFastMemKind = [&](bool IsStore, IR::OpSize Size) noexcept {
    const uint32_t W = static_cast<uint32_t>(Size);
    const uint32_t Shift = (W == 1u ? 0u : W == 2u ? 1u : W == 4u ? 2u : W == 8u ? 3u : W == 16u ? 4u : 5u);
    DistinctFastMemKindMask |= 1u << ((IsStore ? 6u : 0u) + Shift);
    if (Shift < 5u) {
      const uint32_t EnumIdx = (IsStore ? 5u : 0u) + Shift; // matches WasmFastMemKind::Load8..Store128
      if (FastMemKindUseCount[EnumIdx] < UINT16_MAX) {
        ++FastMemKindUseCount[EnumIdx];
      }
    }
  };
  // The guest instruction that owns each block, taken from the most recent
  // OP_GUESTOPCODE marker. Internal blocks carry no marker of their own, so
  // this is the only lowering-time source for their restart RIP.
  const size_t NumScanBlocks = Blocks.size();
  auto& BlockOwnerRIP = Scratch.BlockOwnerRIP;
  BlockOwnerRIP.resize(NumScanBlocks);
  auto& BlockFirstMarkerRIP = Scratch.BlockFirstMarkerRIP;
  BlockFirstMarkerRIP.resize(NumScanBlocks);
  auto& BlockGuestInsnCount = Scratch.BlockGuestInsnCount;
  BlockGuestInsnCount.resize(NumScanBlocks);
  uint64_t RunningMarkerRIP = 0;
  auto& UncondSucc = Scratch.UncondSucc;
  UncondSucc.resize(NumScanBlocks);
  auto& ExitConstRIPs = Scratch.ExitConstRIPs;
  ExitConstRIPs.clear();
  auto& BlockDirtyRegisters = Scratch.BlockDirtyRegisters;
  BlockDirtyRegisters.resize(NumScanBlocks);
  GuestRegisterMask AllDirtyRegisters = DirtyRegisters;
  bool CanCacheExtGPR = true;
  bool CanCacheExtVec = true;
  uint32_t GuestMemOpCount = 0;
  auto& BlockMemOpCount = Scratch.BlockMemOpCount;
  BlockMemOpCount.resize(NumScanBlocks);
  auto& BlockStoreOpCount = Scratch.BlockStoreOpCount;
  BlockStoreOpCount.resize(NumScanBlocks);
  auto& BlockHasMaskedVecOp = Scratch.BlockHasMaskedVecOp;
  BlockHasMaskedVecOp.resize(NumScanBlocks);
  auto& BlockHasNZCVSelect = Scratch.BlockHasNZCVSelect;
  BlockHasNZCVSelect.resize(NumScanBlocks);
  auto& BlockHasFlagOp = Scratch.BlockHasFlagOp;
  BlockHasFlagOp.resize(NumScanBlocks);
  auto& BlockHasShiftOp = Scratch.BlockHasShiftOp;
  BlockHasShiftOp.resize(NumScanBlocks);
  auto& BlockHasLoadContext = Scratch.BlockHasLoadContext;
  BlockHasLoadContext.resize(NumScanBlocks);
  bool HasWasmCheckAlign64 = false;
  for (uint32_t BlockIdx = 0; BlockIdx < Blocks.size(); ++BlockIdx) {
    auto& Block = Blocks[BlockIdx];
    Block.OpStart = static_cast<uint32_t>(Scratch.AllOps.size());
    Block.TermNode = nullptr;
    Block.TermOp = IR::IROps::OP_DUMMY;
    ConstTracker.Reset();
    DirtyRegisters = GuestRegisterMask {};
    if (BlockArm64SpDirty) {
      BlockArm64Sp.fill(false);
      BlockArm64SpDirty = false;
    }
    bool HasComplexExitOrString = false;
    // Z2 W572: Accumulate per-block counters in local scalars to avoid repeated
    // vector-pointer reloads inside the hot allops_scan loop (100% byte-exact).
    BlockOwnerRIP[BlockIdx] = RunningMarkerRIP;
    uint64_t CurFirstMarkerRIP = 0;
    uint32_t CurGuestInsns = 0;
    uint32_t CurMemOps = 0;
    uint32_t CurStoreOps = 0;
    UncondSucc[BlockIdx] = std::nullopt;
    BlockDirtyRegisters[BlockIdx] = GuestRegisterMask {};
    BlockHasMaskedVecOp[BlockIdx] = 0;
    BlockHasNZCVSelect[BlockIdx] = 0;
    BlockHasFlagOp[BlockIdx] = 0;
    BlockHasShiftOp[BlockIdx] = 0;
    BlockHasLoadContext[BlockIdx] = 0;
    for (auto [CodeNode, IROp] : IR.GetCode(Block.Node)) {
      Scratch.AllOps.emplace_back(CodeNode, IROp);
      const uint8_t OpFlags = kPreScanOpFlags[static_cast<size_t>(IROp->Op)];
      if (OpFlags & kOpFastIgnore) {
        continue;
      }
      if (IROp->Op == IR::IROps::OP_GUESTOPCODE) {
        ++CurGuestInsns;
        RunningMarkerRIP =
          ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(IR.GetOp<IR::IROp_GuestOpcode>(CodeNode)->GuestEntryOffset));
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (memory_snapshot() && !isolated_rmw() && snapshot_is_rep_cmps_scas_at(RunningMarkerRIP)) {
          HasRepCmpsOrScasInsn = true;
        }
#endif
        if (CurFirstMarkerRIP == 0) {
          CurFirstMarkerRIP = RunningMarkerRIP;
        }
        continue;
      }
      if (Block.TermNode == nullptr && (OpFlags & kOpBreakTerm)) {
        Block.TermNode = CodeNode;
        Block.TermOp = IROp->Op;
        Block.OpTermLen = static_cast<uint32_t>(Scratch.AllOps.size()) - Block.OpStart;
      }
      if (!(OpFlags & kOpNonMemory)) {
        HasPotentialGuestMem = true;
        if (IROp->Op != IR::IROps::OP_LOADMEM &&
            IROp->Op != IR::IROps::OP_LOADMEMPAIR &&
            IROp->Op != IR::IROps::OP_LOADMEMTSO) {
          HasPotentialGuestStore = true;
        }
      }
      auto IsX86StackBase = [&](IR::OrderedNodeWrapper Addr) {
        if (Addr.IsInvalid()) {
          return false;
        }
        const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
        return Reg.AsRegClass() == IR::RegClass::GPRFixed &&
               (Reg.Reg == FEXCore::X86State::REG_RSP || Reg.Reg == FEXCore::X86State::REG_RBP);
      };
      auto IsArm64SpBase = [&](IR::OrderedNodeWrapper Addr) {
        if (!BlockArm64SpDirty || Addr.IsInvalid()) {
          return false;
        }
        const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Reg)) {
          return BlockArm64Sp[*Slot];
        }
        return false;
      };
      bool IsStackPageOp = false;
      bool IsArm64StackPageOp = false;
      switch (IROp->Op) {
      case IR::IROps::OP_PUSH:
      case IR::IROps::OP_POP:
      case IR::IROps::OP_PUSHTWO:
      case IR::IROps::OP_POPTWO:
        IsStackPageOp = true;
        RecordFastMemKind(IROp->Op == IR::IROps::OP_PUSHTWO, IR::OpSize::i64Bit);
        break;
      case IR::IROps::OP_LOADMEM: {
        ++GuestMemOpCount;
        ++CurMemOps;
        RecordFastMemKind(false, IROp->Size);
        const auto* Load = IR.GetOp<IR::IROp_LoadMem>(CodeNode);
        if (Load->Class == IR::RegClass::GPR || Load->Class == IR::RegClass::FPR) {
          if (IsX86StackBase(Load->Addr)) {
            IsStackPageOp = true;
          } else if (IsArm64SpBase(Load->Addr)) {
            IsArm64StackPageOp = true;
          }
        }
        break;
      }
      case IR::IROps::OP_WASMLOADMEM: {
        ++GuestMemOpCount;
        ++CurMemOps;
        RecordFastMemKind(false, IROp->Size);
        const auto* Load = IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode);
        if ((Load->Class == IR::RegClass::GPR || Load->Class == IR::RegClass::FPR) && IsX86StackBase(Load->Addr)) {
          IsStackPageOp = true;
        }
        break;
      }
      case IR::IROps::OP_STOREMEM: {
        ++GuestMemOpCount;
        ++CurMemOps;
        ++CurStoreOps;
        RecordFastMemKind(true, IROp->Size);
        const auto* Store = IR.GetOp<IR::IROp_StoreMem>(CodeNode);
        if (Store->Class == IR::RegClass::GPR || Store->Class == IR::RegClass::FPR) {
          if (IsX86StackBase(Store->Addr)) {
            IsStackPageOp = true;
          } else if (IsArm64SpBase(Store->Addr)) {
            IsArm64StackPageOp = true;
          }
        }
        break;
      }
      case IR::IROps::OP_LOADMEMTSO:
      case IR::IROps::OP_WASMLOADMEMTSO:
        ++GuestMemOpCount;
        ++CurMemOps;
        RecordFastMemKind(false, IROp->Size);
        break;
      case IR::IROps::OP_STOREMEMTSO:
        ++GuestMemOpCount;
        ++CurMemOps;
        RecordFastMemKind(true, IROp->Size);
        break;
      case IR::IROps::OP_STOREMEMPAIR:
        ++CurStoreOps;
        break;
      case IR::IROps::OP_WASMCHECKALIGNMENT:
        HasWasmCheckAlign64 = true;
        break;
      case IR::IROps::OP_VSTOREVECTORMASKED:
      case IR::IROps::OP_VLOADVECTORMASKED:
      case IR::IROps::OP_WASMLOADVECTORMASKED:
        BlockHasMaskedVecOp[BlockIdx] = 1;
        break;
      case IR::IROps::OP_WASMSYSCALL:
        if (IR.GetOp<IR::IROp_WasmSyscall>(CodeNode)->IsSyscallInst) {
          IsStackPageOp = true;
        }
        break;
      default:
        break;
      }
      if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
        BlockHasLoadContext[BlockIdx] = 1;
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
        if (Load->Class == IR::RegClass::GPR) {
          if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, IROp->Size); ExtIdx && *ExtIdx == 15) {
            if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
              BlockArm64Sp[*Slot] = true;
              BlockArm64SpDirty = true;
            }
          } else if (BlockArm64SpDirty) {
            if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
              BlockArm64Sp[*Slot] = false;
            }
          }
        } else if (BlockArm64SpDirty) {
          if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
            BlockArm64Sp[*Slot] = false;
          }
        }
      } else if (BlockArm64SpDirty) {
        if (IROp->Op == IR::IROps::OP_ADD || IROp->Op == IR::IROps::OP_SUB) {
          if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
            const IR::OrderedNodeWrapper Src1 =
              IROp->Op == IR::IROps::OP_ADD ? IR.GetOp<IR::IROp_Add>(CodeNode)->Src1
                                            : IR.GetOp<IR::IROp_Sub>(CodeNode)->Src1;
            BlockArm64Sp[*Slot] = (IROp->Size == IR::OpSize::i64Bit) && IsArm64SpBase(Src1);
          }
        } else if (IROp->Op == IR::IROps::OP_STOREREGISTER || IROp->Op == IR::IROps::OP_COPY) {
          if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
            const IR::OrderedNodeWrapper Src =
              IROp->Op == IR::IROps::OP_STOREREGISTER ? IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value
                                                      : IR.GetOp<IR::IROp_Copy>(CodeNode)->Source;
            BlockArm64Sp[*Slot] = IsArm64SpBase(Src);
          }
        } else if (IR::GetHasDest(IROp->Op)) {
          if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
            BlockArm64Sp[*Slot] = false;
          }
        }
      }
      if (IsStackPageOp) {
        ++StackPageOpCount;
        if (BlockIdx == EntryBlockIndex) {
          EntryBlockHasStackPageOp = true;
        }
      }
      if (IsArm64StackPageOp) {
        ++Arm64StackPageOpCount;
        if (BlockIdx == EntryBlockIndex) {
          EntryBlockHasArm64StackPageOp = true;
        }
      }
      if (IROp->Op == IR::IROps::OP_WASMSYSCALL) {
        if (IR.GetOp<IR::IROp_WasmSyscall>(CodeNode)->IsSyscallInst) {
          HasDecodedSyscall = true;
          uint64_t KnownRAXVal = 0;
          const bool HasKnownRAX = ConstTracker.HasKnownFixed(FEXCore::X86State::REG_RAX, KnownRAXVal);
          const bool CanInlineX86Syscall =
            SystemImports.ResolveTailTarget && SystemImports.TailBlockType &&
            (SystemImports.FastSyscall || SystemImports.InlineArm64GetpidOffset);
          if (CanInlineX86Syscall &&
              (!HasKnownRAX || KnownRAXVal == 0 || KnownRAXVal == 1 || KnownRAXVal == 24 ||
               KnownRAXVal == 39 || KnownRAXVal == 110 || KnownRAXVal == 186 || KnownRAXVal == 228)) {
            HasInlineableSyscall = true;
          }
          if (GuestAddressSize == IR::OpSize::i64Bit) {
            UsedRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_R11);
            DirtyRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_R11);
          }
        }
        UsedRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RAX);
        DirtyRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RAX);
      } else if (IROp->Op == IR::IROps::OP_SYSCALL && SystemImports.IsArm64Guest &&
                 SystemImports.FastSyscall && (SystemImports.RawSyscallFlags || SystemImports.RawSyscall0)) {
        HasInlineableSyscall = true;
      }
      if (OpFlags & kOpAnySideFlag) {
        if (OpFlags & kOpSSEFloatFast) HasSSEFloatFastPathOp = true;
        if (OpFlags & kOpSyscallOrThunk) HasSyscallOrThunk = true;
        if (OpFlags & kOpWritesMXCSR) WritesMXCSR = true;
        if (OpFlags & kOpComplexExitOrStr) {
          HasComplexExitOrString = true;
          AnyBlockHasComplexExit = true;
        }
      }
      if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
        const uint32_t Off = IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset;
        if (Off < Flags8Offset + 16 && Flags8Offset < Off + 32) {
          WritesSystemFlags = true;
        }
        if (Off < MXCSRStateOffset + 4 && MXCSRStateOffset < Off + 32) {
          WritesMXCSR = true;
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXTPAIR) {
        const uint32_t Off = IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset;
        if (Off < Flags8Offset + 16 && Flags8Offset < Off + 32) {
          WritesSystemFlags = true;
        }
        if (Off < MXCSRStateOffset + 4 && MXCSRStateOffset < Off + 32) {
          WritesMXCSR = true;
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED || IROp->Op == IR::IROps::OP_CONTEXTCLEAR ||
                 IROp->Op == IR::IROps::OP_THUNK) {
        WritesSystemFlags = true;
      }
      if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
        if (Exit->Hint == IR::BranchHint::Return) {
          HasReturnExit = true;
        }
        uint64_t ConstRIP = 0;
        if (ConstTracker.Resolve(Exit->NewRIP, ConstRIP)) {
          ExitConstRIPs.push_back(ConstRIP);
          bool MatchedInternalEntry = false;
          for (const auto& Target : EntryPointTargets) {
            if (Target.GuestRIP == ConstRIP) {
              MatchedInternalEntry = true;
              if (Target.BlockIndex <= BlockIdx) {
                NeedsLoopBudgetCheck[Target.BlockIndex] = true;
                HasExplicitLoopBackEdge = true;
              }
              if (!HasComplexExitOrString && !CheckTF && !WritesCsIdx && Target.BlockIndex != BlockIdx) {
                UncondSucc[BlockIdx] = Target.BlockIndex;
              }
              break;
            }
          }
          // H2-w287a (H3-w212): short loop-tail backward edge <= 256 B outside GuestEntry.
          if (!MatchedInternalEntry && !HasComplexExitOrString && !CheckTF && !WritesCsIdx &&
              Exit->Hint != IR::BranchHint::Return &&
              ConstRIP < GuestEntry && GuestEntry - ConstRIP <= 256) {
            HasExternalBackwardLoopEdge = true;
          }
        } else {
          ExitConstRIPs.push_back(std::nullopt);
          if ((Exit->Hint == IR::BranchHint::None &&
               EntryPointTargets.size() >= 2 && EntryPointTargets.size() <= 64) ||
              (Exit->Hint == IR::BranchHint::Return && EntryPointTargets.size() <= 8) ||
              (Exit->Hint != IR::BranchHint::Return && EntryPointTargets.size() <= 4)) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.BlockIndex <= BlockIdx) {
                NeedsLoopBudgetCheck[Target.BlockIndex] = true;
              }
            }
          }
        }
      } else if (IROp->Op == IR::IROps::OP_JUMP) {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
          const uint32_t TargetIdx = static_cast<uint32_t>(Target);
          if (TargetIdx <= BlockIdx) {
            NeedsLoopBudgetCheck[TargetIdx] = true;
            HasExplicitLoopBackEdge = true;
          }
          if (!HasComplexExitOrString && TargetIdx != BlockIdx) {
            UncondSucc[BlockIdx] = TargetIdx;
          }
        }
      } else if (IROp->Op == IR::IROps::OP_CONDJUMP) {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
        if (BlockIdx + 1 < Blocks.size() && (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary)) {
          const auto TrueID = Jump->TrueBlock.ID().Value;
          const auto FalseID = Jump->FalseBlock.ID().Value;
          const auto NextID = Blocks[BlockIdx + 1].NodeID.Value;
          if ((TrueID == Block.NodeID.Value && FalseID == NextID) || (FalseID == Block.NodeID.Value && TrueID == NextID)) {
            Block.SelfLoopBranch = IROp;
          }
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
            Target >= 0 && static_cast<uint32_t>(Target) <= BlockIdx) {
          NeedsLoopBudgetCheck[Target] = true;
          HasExplicitLoopBackEdge = true;
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
            Target >= 0 && static_cast<uint32_t>(Target) <= BlockIdx) {
          NeedsLoopBudgetCheck[Target] = true;
          HasExplicitLoopBackEdge = true;
        }
      }
      // Z2 W552/W553: Fused kTempGprMeta lookup replacing out-of-line IR::GetRAArgs()
      // (dropped flat W552 kAllOpsTailOp filter to keep code lean).
      const uint8_t TgpMeta = kTempGprMeta[static_cast<size_t>(IROp->Op)];
      const bool OpHasDest = (TgpMeta & 0x10u) != 0u;
      if (OpHasDest) {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(CodeNode));
      }
      const uint8_t NumArgs = static_cast<uint8_t>(TgpMeta & 0x0Fu);
      for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
        const auto Arg = IROp->Args[ArgIdx];
        if (Arg.IsInvalid()) {
          continue;
        }
        if (Arg.IsImmediate()) {
          MarkPhysicalRegister(IR::PhysicalRegister(Arg));
        } else {
          const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
          if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
            MarkPhysicalRegister(IR::PhysicalRegister(IR.GetNode(Arg)));
          }
        }
      }
      switch (IROp->Op) {
      case IR::IROps::OP_PUSHTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PushTwo>(CodeNode);
        MarkDirtyWrapper(Op->Addr);
        break;
      }
      case IR::IROps::OP_POP: {
        const auto* Op = IR.GetOp<IR::IROp_Pop>(CodeNode);
        MarkDirtyWrapper(Op->InoutAddr);
        MarkDirtyWrapper(Op->OutValue);
        break;
      }
      case IR::IROps::OP_POPTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
        MarkDirtyWrapper(Op->InoutAddr);
        MarkDirtyWrapper(Op->OutValue1);
        MarkDirtyWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_CASPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_CASPair>(CodeNode);
        MarkDirtyWrapper(Op->OutLo);
        MarkDirtyWrapper(Op->OutHi);
        break;
      }
      case IR::IROps::OP_LOADMEMPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
        MarkDirtyWrapper(Op->OutValue1);
        MarkDirtyWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_DIV: {
        const auto* Op = IR.GetOp<IR::IROp_Div>(CodeNode);
        MarkDirtyWrapper(Op->OutQuotient);
        MarkDirtyWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_UDIV: {
        const auto* Op = IR.GetOp<IR::IROp_UDiv>(CodeNode);
        MarkDirtyWrapper(Op->OutQuotient);
        MarkDirtyWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_CPUID: {
        HasUnexpectedMaterializeOp = true;
        break;
      }
      case IR::IROps::OP_XGETBV: {
        HasUnexpectedMaterializeOp = true;
        const auto* Op = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
        MarkDirtyWrapper(Op->OutEAX);
        MarkDirtyWrapper(Op->OutEDX);
        break;
      }
      case IR::IROps::OP_F64SINCOS: {
        const auto* Op = IR.GetOp<IR::IROp_F64SINCOS>(CodeNode);
        MarkDirtyWrapper(Op->OutSin);
        MarkDirtyWrapper(Op->OutCos);
        break;
      }
      case IR::IROps::OP_F80SINCOS: {
        const auto* Op = IR.GetOp<IR::IROp_F80SINCOS>(CodeNode);
        MarkDirtyWrapper(Op->OutSin);
        MarkDirtyWrapper(Op->OutCos);
        break;
      }
      case IR::IROps::OP_LOADREGISTER: {
        const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
        if (Op->Class == IR::RegClass::GPR && Op->Reg < GuestGPRCount) {
          UsedRegisters.GPRMask |= (1u << Op->Reg);
        } else if ((Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) && Op->Reg < XMMRegisterCount) {
          UsedRegisters.XMMMask |= (1u << Op->Reg);
        }
        break;
      }
      case IR::IROps::OP_STOREREGISTER: {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(CodeNode));
        break;
      }
      case IR::IROps::OP_LOADPF:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.PF = true;
        ReadPF = true;
        break;
      case IR::IROps::OP_STOREPF:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.PF = true;
        DirtyRegisters.PF = true;
        ++StorePFCount;
        break;
      case IR::IROps::OP_LOADAF:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.AF = true;
        ReadAF = true;
        break;
      case IR::IROps::OP_STOREAF:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.AF = true;
        DirtyRegisters.AF = true;
        ++StoreAFCount;
        break;
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
        BlockHasFlagOp[BlockIdx] = 1;
        BlockHasNZCVSelect[BlockIdx] = 1;
        UsedRegisters.NZCV = true;
        break;
      case IR::IROps::OP_NZCVSELECTV:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.NZCV = true;
        break;
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_CONDSUBNZCV:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_RMIFNZCV:
      case IR::IROps::OP_SETSMALLNZV:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
      case IR::IROps::OP_CMPPAIRZ:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
      case IR::IROps::OP_FCMP:
      case IR::IROps::OP_AXFLAG:
        BlockHasFlagOp[BlockIdx] = 1;
        UsedRegisters.NZCV = true;
        DirtyRegisters.NZCV = true;
        break;
      case IR::IROps::OP_PARITY:
      case IR::IROps::OP_NEG:
        BlockHasFlagOp[BlockIdx] = 1;
        break;
      case IR::IROps::OP_LSHL:
      case IR::IROps::OP_LSHR:
      case IR::IROps::OP_ASHR:
        BlockHasShiftOp[BlockIdx] = 1;
        break;
      case IR::IROps::OP_RDRAND:
        HasUnexpectedMaterializeOp = true;
        UsedRegisters.NZCV = true;
        DirtyRegisters.NZCV = true;
        break;
      case IR::IROps::OP_MEMCPY: {
        HasStringMemOp = true;
        const auto* Op = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
        MarkDirtyWrapper(Op->OutDstAddress);
        MarkDirtyWrapper(Op->OutSrcAddress);
        constexpr uint32_t MemcpyRegs =
          (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RSI) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemcpyRegs;
        DirtyRegisters.GPRMask |= MemcpyRegs;
        break;
      }
      case IR::IROps::OP_WASMREPMEMCPY32: {
        HasStringMemOp = true;
        const auto* Op = IR.GetOp<IR::IROp_WasmRepMemCpy32>(CodeNode);
        MarkDirtyWrapper(Op->OutDstAddress);
        MarkDirtyWrapper(Op->OutSrcAddress);
        constexpr uint32_t MemcpyRegs =
          (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RSI) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemcpyRegs;
        DirtyRegisters.GPRMask |= MemcpyRegs;
        break;
      }
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_WASMREPMEMSET32: {
        HasStringMemOp = true;
        constexpr uint32_t MemsetRegs = (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemsetRegs;
        DirtyRegisters.GPRMask |= MemsetRegs;
        break;
      }
      case IR::IROps::OP_LOADCONTEXT:
      case IR::IROps::OP_STORECONTEXT: {
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXT;
        const uint32_t Offset = IsStore
          ? IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Offset;
        const IR::RegClass CtxClass = IsStore
          ? IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Class
          : IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Class;
        auto ContextAccessBytes = [](IR::OpSize Size) noexcept -> uint64_t {
          switch (Size) {
          case IR::OpSize::i8Bit: return 1;
          case IR::OpSize::i16Bit: return 2;
          case IR::OpSize::i32Bit: return 4;
          case IR::OpSize::i64Bit: return 8;
          case IR::OpSize::i128Bit: return 16;
          case IR::OpSize::i256Bit: return 32;
          default: return 32;
          }
        };
        const uint64_t AccessBytes = ContextAccessBytes(IROp->Size);
        if (ContextAccessOverlapsExtGPR(Offset, AccessBytes)) {
          if (const auto ExtIdx = (CtxClass == IR::RegClass::GPR) ? TryGetExtGPRIndex(Offset, IROp->Size) : std::nullopt) {
            UsedRegisters.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtIdx);
            if (IsStore) {
              DirtyRegisters.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtIdx);
            }
          } else {
            CanCacheExtGPR = false;
          }
        }
        if (ContextAccessOverlapsExtVec(Offset, AccessBytes)) {
          if (const auto ExtIdx = (CtxClass == IR::RegClass::FPR) ? TryGetExtVecIndex(Offset, IROp->Size) : std::nullopt) {
            UsedRegisters.ExtVecMask |= static_cast<uint16_t>(1u << *ExtIdx);
            if (IsStore) {
              DirtyRegisters.ExtVecMask |= static_cast<uint16_t>(1u << *ExtIdx);
            }
          } else {
            CanCacheExtVec = false;
          }
        }
        MarkContextOverlap(Offset, AccessBytes, IsStore);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: {
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXTPAIR;
        if (!IsStore) {
          const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
          MarkDirtyWrapper(Op->OutValue1);
          MarkDirtyWrapper(Op->OutValue2);
        }
        const uint32_t Offset = IsStore
          ? IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_LoadContextPair>(CodeNode)->Offset;
        auto ContextPairBytes = [](IR::OpSize Size) noexcept -> uint64_t {
          switch (Size) {
          case IR::OpSize::i8Bit: return 2;
          case IR::OpSize::i16Bit: return 4;
          case IR::OpSize::i32Bit: return 8;
          case IR::OpSize::i64Bit: return 16;
          case IR::OpSize::i128Bit: return 32;
          case IR::OpSize::i256Bit: return 64;
          default: return 32;
          }
        };
        const uint64_t PairBytes = ContextPairBytes(IROp->Size);
        if (ContextAccessOverlapsExtGPR(Offset, PairBytes)) {
          CanCacheExtGPR = false;
        }
        if (ContextAccessOverlapsExtVec(Offset, PairBytes)) {
          CanCacheExtVec = false;
        }
        MarkContextOverlap(Offset, PairBytes, IsStore);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED: {
        HasUnexpectedMaterializeOp = true;
        CanCacheExtGPR = false;
        CanCacheExtVec = false;
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED;
        const uint32_t BaseOffset = IsStore
          ? IR.GetOp<IR::IROp_StoreContextIndexed>(CodeNode)->BaseOffset
          : IR.GetOp<IR::IROp_LoadContextIndexed>(CodeNode)->BaseOffset;
        if (BaseOffset < offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data) + XMMRegisterCount * VectorRegisterBytes) {
          UsedRegisters = GuestRegisterMask::All();
          if (IsStore) {
            DirtyRegisters = GuestRegisterMask::All();
          }
        }
        if (IsStore) {
          WritesCsIdx = true;
        }
        break;
      }
      case IR::IROps::OP_CONTEXTCLEAR:
      case IR::IROps::OP_THUNK:
        HasUnexpectedMaterializeOp = true;
        CanCacheExtGPR = false;
        CanCacheExtVec = false;
        UsedRegisters = GuestRegisterMask::All();
        DirtyRegisters = GuestRegisterMask::All();
        WritesCsIdx = true;
        break;
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_CYCLECOUNTER:
      case IR::IROps::OP_PROCESSORID:
      case IR::IROps::OP_WASMLOADSEGMENTDESCRIPTOR:
      case IR::IROps::OP_TELEMETRYSETVALUE:
        HasUnexpectedMaterializeOp = true;
        break;
      default: break;
      }
      ConstTracker.ObserveWithHasDest(CodeNode, IROp, OpHasDest);
      if (OpFlags & kOpBreakTerm) {
        break;
      }

      if (IROp->Op == IR::IROps::OP_WASMSHA256RNDS2 && !SHA256LocalBase) {
        // Allocate only for functions that use SHA. Spill slots keep their own indices.
        Require(Locals.size() <= std::numeric_limits<uint32_t>::max() - 8, "Wasm64 SHA local index overflows");
        SHA256LocalBase = static_cast<uint32_t>(Locals.size()) + 1;
        Locals.insert(Locals.end(), 8, ValType::I32);
      }
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (memory_snapshot() && !isolated_rmw() && !RmwSavedFlagsBase &&
          IROp->Op == IR::IROps::OP_STOREMEMTSO) {
        const auto* Store = IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode);
        if (Store->Class == IR::RegClass::GPR) {
          Require(Locals.size() <= std::numeric_limits<uint32_t>::max() - 3, "Wasm64 RMW saved-flag local index overflows");
          RmwSavedFlagsBase = static_cast<uint32_t>(Locals.size()) + 1;
          Locals.push_back(ValType::I64); // pre-RMW PF
          Locals.push_back(ValType::I64); // pre-RMW AF
          Locals.push_back(ValType::I32); // pre-RMW NZCV
        }
      }
#endif
      uint32_t Slot;
      IR::RegClass Class;
      if (IROp->Op == IR::IROps::OP_SPILLREGISTER) {
        const auto* Spill = IR.GetOp<IR::IROp_SpillRegister>(CodeNode);
        Slot = Spill->Slot;
        Class = Spill->Class;
      } else if (IROp->Op == IR::IROps::OP_FILLREGISTER) {
        const auto* Fill = IR.GetOp<IR::IROp_FillRegister>(CodeNode);
        Slot = Fill->Slot;
        Class = Fill->Class;
      } else {
        continue;
      }
      Require(Class == IR::RegClass::GPR || Class == IR::RegClass::FPR, "Wasm64 spill slot has an unsupported register class");
      const bool Vector = Class == IR::RegClass::FPR;
      if (Vector) {
        Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 vector spills require 128-bit values");
      } else {
        (void)ScalarSize(IROp->Size);
      }
      Require(Locals.size() < std::numeric_limits<uint32_t>::max(), "Wasm64 spill local index overflows");
      const uint32_t Local = static_cast<uint32_t>(Locals.size()) + 1;
      if (SpillLocals.emplace(SpillLocalKey(Slot, Class), Local).second) {
        Locals.push_back(Vector ? CodeEmitter::ValType::V128 : CodeEmitter::ValType::I64);
      }
    }
    Block.OpFullLen = static_cast<uint32_t>(Scratch.AllOps.size()) - Block.OpStart;
    if (Block.TermNode == nullptr) {
      Block.OpTermLen = Block.OpFullLen;
    }
    BlockFirstMarkerRIP[BlockIdx] = CurFirstMarkerRIP;
    BlockGuestInsnCount[BlockIdx] = CurGuestInsns;
    BlockMemOpCount[BlockIdx] = CurMemOps;
    BlockStoreOpCount[BlockIdx] = CurStoreOps;
    BlockDirtyRegisters[BlockIdx] = DirtyRegisters;
    AllDirtyRegisters.GPRMask |= DirtyRegisters.GPRMask;
    AllDirtyRegisters.ExtGPRMask |= DirtyRegisters.ExtGPRMask;
    AllDirtyRegisters.XMMMask |= DirtyRegisters.XMMMask;
    AllDirtyRegisters.ExtVecMask |= DirtyRegisters.ExtVecMask;
    AllDirtyRegisters.NZCV = AllDirtyRegisters.NZCV || DirtyRegisters.NZCV;
    AllDirtyRegisters.PF = AllDirtyRegisters.PF || DirtyRegisters.PF;
    AllDirtyRegisters.AF = AllDirtyRegisters.AF || DirtyRegisters.AF;
  }
  const bool CacheExtGPR = CanCacheExtGPR && ((UsedRegisters.ExtGPRMask | AllDirtyRegisters.ExtGPRMask) != 0);
  const bool ClearExtGPR = !CacheExtGPR && AllDirtyRegisters.ExtGPRMask != 0;
  if (!CacheExtGPR) {
    UsedRegisters.ExtGPRMask = 0;
    AllDirtyRegisters.ExtGPRMask = 0;
  }
  const bool CacheExtVec = CanCacheExtVec && ((UsedRegisters.ExtVecMask | AllDirtyRegisters.ExtVecMask) != 0);
  const bool ClearExtVec = !CacheExtVec && AllDirtyRegisters.ExtVecMask != 0;
  if (!CacheExtVec) {
    UsedRegisters.ExtVecMask = 0;
    AllDirtyRegisters.ExtVecMask = 0;
  }
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot() && !isolated_rmw() && HasRepCmpsOrScasInsn) {
    Require(Locals.size() <= std::numeric_limits<uint32_t>::max() - 3, "Wasm64 REP entry-flag local index overflows");
    RepEntryFlagsBase = static_cast<uint32_t>(Locals.size()) + 1;
    Locals.push_back(ValType::I64); // per-REP-insn entry PF
    Locals.push_back(ValType::I64); // per-REP-insn entry AF
    Locals.push_back(ValType::I32); // per-REP-insn entry normalized NZCV
  }
#endif
  auto BlockFullOps = [&](size_t Bi) -> std::span<const OpPair> {
    return std::span<const OpPair>(Scratch.AllOps).subspan(Blocks[Bi].OpStart, Blocks[Bi].OpFullLen);
  };
  auto BlockTermOps = [&](size_t Bi) -> std::span<const OpPair> {
    return std::span<const OpPair>(Scratch.AllOps).subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
  };
  // H2-w285: For zero-read PF/AF written at most twice in loop-free regions
  // without syscalls/thunks/unexpected materializers, skip BOTH the prologue load
  // and ALL epilogue/fault stores and write directly to Frame->State.{pf_raw,af_raw}.
  // Capping at <= 2 sites avoids replacing coalesced exit stores on flag-heavy blocks
  // (e.g. json_encode_ascii_copy, libz_inflate). Non-writing exits and faults preserve
  // the exact incoming sentinel.
  const bool AnyRawLoop = HasExplicitLoopBackEdge ||
    std::any_of(NeedsLoopBudgetCheck.begin(), NeedsLoopBudgetCheck.end(), [](uint8_t Needed) { return Needed != 0; });
  const bool WriteThroughSafe =
    !CheckTF && !WritesCsIdx && !HasUnexpectedMaterializeOp && !HasSyscallOrThunk && !AnyRawLoop;
  const bool WriteThroughPF = WriteThroughSafe && !ReadPF && AllDirtyRegisters.PF && StorePFCount <= 2;
  const bool WriteThroughAF = WriteThroughSafe && !ReadAF && AllDirtyRegisters.AF && StoreAFCount <= 2;
  if (WriteThroughPF) {
    UsedRegisters.PF = false;
    AllDirtyRegisters.PF = false;
  }
  if (WriteThroughAF) {
    UsedRegisters.AF = false;
    AllDirtyRegisters.AF = false;
  }
  // Z2 W572: Fuse up to 4 BlockDirtyRegisters clear loops into a single guarded pass.
  if (ClearExtGPR || ClearExtVec || WriteThroughPF || WriteThroughAF) {
    for (auto& Mask : BlockDirtyRegisters) {
      if (ClearExtGPR) Mask.ExtGPRMask = 0;
      if (ClearExtVec) Mask.ExtVecMask = 0;
      if (WriteThroughPF) Mask.PF = false;
      if (WriteThroughAF) Mask.AF = false;
    }
  }
  DirtyRegisters = AllDirtyRegisters;
  thread_local fextl::vector<uint8_t> RawBackedgeTargets;
  RawBackedgeTargets.assign(NeedsLoopBudgetCheck.begin(), NeedsLoopBudgetCheck.end());
  const bool AnyRawInteriorBackedge = AnyRawLoop &&
    std::any_of(NeedsLoopBudgetCheck.begin() + 1, NeedsLoopBudgetCheck.end(), [](bool Needed) { return Needed; });
  if (AnyRawLoop && EntryPointTargets.size() <= 4) {
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if (Bi == EntryBlockIndex || !NeedsLoopBudgetCheck[Bi] || !UncondSucc[Bi].has_value()) {
        continue;
      }
      uint32_t Cur = *UncondSucc[Bi];
      bool ReachesKeptCheck = false;
      for (uint32_t Steps = 0; Steps < Blocks.size(); ++Steps) {
        if (Cur == Bi) {
          break;
        }
        if (NeedsLoopBudgetCheck[Cur]) {
          ReachesKeptCheck = true;
          break;
        }
        if (!UncondSucc[Cur].has_value()) {
          break;
        }
        Cur = *UncondSucc[Cur];
      }
      if (ReachesKeptCheck) {
        NeedsLoopBudgetCheck[Bi] = false;
      }
    }
  }
  if (PhaseProf) {
    ProfT2 = PhaseProfileNowNs();
    PhaseProf->IrAllOpsScanNs += ProfT2 - ProfT1;
  }
  auto& BlockReturnTargets = Scratch.BlockReturnTargets;
  BlockReturnTargets.resize(Blocks.size());
  for (auto& V : BlockReturnTargets) {
    V.clear();
  }
  auto& InternalExitTarget = Scratch.InternalExitTarget;
  InternalExitTarget.assign(Blocks.size(), -1);
  if (!CheckTF && !WritesCsIdx) {
    const uint32_t NumBlocksPre = static_cast<uint32_t>(Blocks.size());
    thread_local fextl::vector<fextl::vector<uint32_t>> NonCallSuccs;
    thread_local fextl::vector<fextl::vector<Wasm64::LoweringContext::EntryPointTarget>> CalleeReturnSites;
    bool AnyCalleeReturnSite = false;
    if (NumBlocksPre > 1) {
      if (NonCallSuccs.size() < NumBlocksPre) {
        NonCallSuccs.resize(NumBlocksPre);
      }
      if (CalleeReturnSites.size() < NumBlocksPre) {
        CalleeReturnSites.resize(NumBlocksPre);
      }
      for (uint32_t BlockIdx = 0; BlockIdx < NumBlocksPre; ++BlockIdx) {
        NonCallSuccs[BlockIdx].clear();
        CalleeReturnSites[BlockIdx].clear();
      }
    }
    for (uint32_t BlockIdx = 0; BlockIdx < NumBlocksPre; ++BlockIdx) {
      // Z2 W545: BlockTermOps stops at TermNode (the first kOpBreakTerm op).
      // Jump/CondJump/Break/Cpuid/CallbackReturn/Dummy never consult ConstTracker,
      // so skip Reset() + full-block ConstTracker.Observe() loops in O(1).
      const auto& FastB = Blocks[BlockIdx];
      if (FastB.TermOp == IR::IROps::OP_JUMP) {
        if (NumBlocksPre > 1) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(FastB.TermNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
        }
        continue;
      }
      if (FastB.TermOp == IR::IROps::OP_CONDJUMP) {
        if (NumBlocksPre > 1) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(FastB.TermNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
        }
        continue;
      }
      if (FastB.TermOp != IR::IROps::OP_EXITFUNCTION &&
          FastB.TermOp != IR::IROps::OP_WASMSYSCALL &&
          FastB.TermOp != IR::IROps::OP_SYSCALL) {
        continue;
      }
      ConstTracker.Reset();
      for (const auto [CodeNode, IROp] : BlockTermOps(BlockIdx)) {
        if (IROp->Op == IR::IROps::OP_JUMP) {
          if (NumBlocksPre > 1) {
            const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
            if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
              NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
            }
          }
        } else if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          if (NumBlocksPre > 1) {
            const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
            if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
              NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
            }
            if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
              NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
            }
          }
        } else if (IROp->Op == IR::IROps::OP_WASMSYSCALL || IROp->Op == IR::IROps::OP_SYSCALL) {
          std::optional<uint32_t> NextBlockIdx;
          if (ConstTracker.LastConstantRIP.has_value()) {
            const uint64_t NextRIP =
              IROp->Op == IR::IROps::OP_WASMSYSCALL ? (*ConstTracker.LastConstantRIP + 2) : *ConstTracker.LastConstantRIP;
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == NextRIP) {
                NextBlockIdx = Target.BlockIndex;
                break;
              }
            }
          }
          if (!NextBlockIdx.has_value() && BlockIdx + 1 < Blocks.size() && Blocks[BlockIdx + 1].Header->EntryPoint) {
            NextBlockIdx = BlockIdx + 1;
          }
          if (NextBlockIdx.has_value()) {
            if (NumBlocksPre > 1) {
              NonCallSuccs[BlockIdx].push_back(*NextBlockIdx);
            }
            Blocks[BlockIdx].TermSyscallNextBlock = static_cast<int32_t>(*NextBlockIdx);
          }
        } else if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          uint64_t ConstRIP = 0;
          const bool HasConstRIP = ConstTracker.Resolve(Exit->NewRIP, ConstRIP);
          Blocks[BlockIdx].TermExitHasConstRIP = HasConstRIP;
          if (HasConstRIP && InternalExitTarget[BlockIdx] < 0) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == ConstRIP) {
                InternalExitTarget[BlockIdx] = static_cast<int32_t>(Target.BlockIndex);
                break;
              }
            }
          }
          if (Exit->Hint == IR::BranchHint::Call) {
            std::optional<uint32_t> RetBlockIdx;
            if (!Exit->CallReturnBlock.IsInvalid()) {
              if (const int32_t RetTarget = BlockIndexByNode.Find(Exit->CallReturnBlock.ID().Value); RetTarget >= 0) {
                RetBlockIdx = static_cast<uint32_t>(RetTarget);
              }
            }
            if (!RetBlockIdx.has_value() && !Exit->CallReturnAddress.IsInvalid()) {
              uint64_t RetRIP = 0;
              if (ConstTracker.Resolve(Exit->CallReturnAddress, RetRIP)) {
                for (const auto& Target : EntryPointTargets) {
                  if (Target.GuestRIP == RetRIP) {
                    RetBlockIdx = Target.BlockIndex;
                    break;
                  }
                }
              }
            }
            if (RetBlockIdx.has_value() && NumBlocksPre > 1) {
              NonCallSuccs[BlockIdx].push_back(*RetBlockIdx);
              if (HasConstRIP) {
                for (const auto& Target : EntryPointTargets) {
                  if (Target.GuestRIP == ConstRIP) {
                    auto& Sites = CalleeReturnSites[Target.BlockIndex];
                    const bool Exists = std::any_of(Sites.begin(), Sites.end(),
                                                    [Idx = *RetBlockIdx](const auto& S) { return S.BlockIndex == Idx; });
                    if (!Exists) {
                      const uint64_t RetRIP = Blocks[*RetBlockIdx].Header->EntryPoint
                        ? (GuestEntry + Blocks[*RetBlockIdx].Header->GuestEntryOffset)
                        : ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Blocks[*RetBlockIdx].Header->GuestEntryOffset));
                      Sites.push_back({RetRIP, *RetBlockIdx});
                      AnyCalleeReturnSite = true;
                    }
                    break;
                  }
                }
              }
            }
          } else if (HasConstRIP && NumBlocksPre > 1) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == ConstRIP) {
                NonCallSuccs[BlockIdx].push_back(Target.BlockIndex);
                break;
              }
            }
          }
        }
        ConstTracker.Observe(CodeNode, IROp);
      }
    }
    if (AnyCalleeReturnSite) {
      thread_local fextl::vector<uint8_t> Visited;
      thread_local fextl::vector<uint32_t> Queue;
      Visited.assign(Blocks.size(), 0);
      Queue.clear();
      for (uint32_t CalleeIdx = 0; CalleeIdx < Blocks.size(); ++CalleeIdx) {
        if (CalleeReturnSites[CalleeIdx].empty()) {
          continue;
        }
        std::fill(Visited.begin(), Visited.end(), 0);
        Queue.clear();
        Visited[CalleeIdx] = 1;
        Queue.push_back(CalleeIdx);
        for (size_t QHead = 0; QHead < Queue.size(); ++QHead) {
          const uint32_t B = Queue[QHead];
          auto& Dest = BlockReturnTargets[B];
          for (const auto& Site : CalleeReturnSites[CalleeIdx]) {
            if (Dest.size() >= 16) {
              break;
            }
            const bool Exists = std::any_of(Dest.begin(), Dest.end(),
                                            [Idx = Site.BlockIndex](const auto& S) { return S.BlockIndex == Idx; });
            if (!Exists) {
              Dest.push_back(Site);
            }
          }
          for (const uint32_t Succ : NonCallSuccs[B]) {
            if (!Visited[Succ]) {
              Visited[Succ] = 1;
              Queue.push_back(Succ);
            }
          }
        }
      }
    }
  }

  auto& ReachDirtyRegisters = Scratch.ReachDirtyRegisters;
  ReachDirtyRegisters.assign(Blocks.size(), DirtyRegisters);
  auto& BlockInLoop = Scratch.BlockInLoop;
  BlockInLoop.assign(Blocks.size(), 1);
  bool DisableMegaSccMru = false;
  if (!CheckTF && !WritesCsIdx && Blocks.size() == 1) {
    ReachDirtyRegisters[0] = BlockDirtyRegisters[0];
  } else if (!CheckTF && !WritesCsIdx && EntryPointTargets.size() <= 64) {
    // Z2 W566: Flat CSR ForwardSuccs (eliminates per-block heap vectors & improves L1 locality).
    thread_local fextl::vector<uint32_t> ForwardSuccData;
    thread_local fextl::vector<uint32_t> ForwardSuccOff;
    const uint32_t NumBlocks = static_cast<uint32_t>(Blocks.size());
    ForwardSuccData.clear();
    ForwardSuccOff.resize(NumBlocks + 1u);
    for (uint32_t BlockIdx = 0; BlockIdx < NumBlocks; ++BlockIdx) {
      ForwardSuccOff[BlockIdx] = static_cast<uint32_t>(ForwardSuccData.size());
      ReachDirtyRegisters[BlockIdx] = BlockDirtyRegisters[BlockIdx];
      const auto& B = Blocks[BlockIdx];
      switch (B.TermOp) {
      case IR::IROps::OP_JUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(B.TermNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
          ForwardSuccData.push_back(static_cast<uint32_t>(Target));
        }
        break;
      }
      case IR::IROps::OP_CONDJUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(B.TermNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
          ForwardSuccData.push_back(static_cast<uint32_t>(Target));
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
          ForwardSuccData.push_back(static_cast<uint32_t>(Target));
        }
        break;
      }
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL: {
        if (B.TermSyscallNextBlock >= 0) {
          ForwardSuccData.push_back(static_cast<uint32_t>(B.TermSyscallNextBlock));
        }
        break;
      }
      case IR::IROps::OP_EXITFUNCTION: {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(B.TermNode);
        if (InternalExitTarget[BlockIdx] >= 0) {
          ForwardSuccData.push_back(static_cast<uint32_t>(InternalExitTarget[BlockIdx]));
        } else if (Exit->Hint == IR::BranchHint::Return) {
          for (const auto& Site : BlockReturnTargets[BlockIdx]) {
            ForwardSuccData.push_back(Site.BlockIndex);
          }
          if (!B.TermExitHasConstRIP && BlockReturnTargets[BlockIdx].empty() && EntryPointTargets.size() <= 8) {
            for (const auto& Target : EntryPointTargets) {
              ForwardSuccData.push_back(Target.BlockIndex);
            }
          }
        } else if (!B.TermExitHasConstRIP &&
                   (EntryPointTargets.size() <= 4 ||
                    (Exit->Hint == IR::BranchHint::None && EntryPointTargets.size() <= 64))) {
          for (const auto& Target : EntryPointTargets) {
            ForwardSuccData.push_back(Target.BlockIndex);
          }
        }
        break;
      }
      default:
        break;
      }
    }
    ForwardSuccOff[NumBlocks] = static_cast<uint32_t>(ForwardSuccData.size());
    bool Changed = true;
    while (Changed) {
      Changed = false;
      for (uint32_t Bi = 0; Bi < NumBlocks; ++Bi) {
        const auto& Src = ReachDirtyRegisters[Bi];
        const uint32_t S0 = ForwardSuccOff[Bi];
        const uint32_t S1 = ForwardSuccOff[Bi + 1u];
        for (uint32_t SI = S0; SI < S1; ++SI) {
          const uint32_t Succ = ForwardSuccData[SI];
          auto& Dst = ReachDirtyRegisters[Succ];
          const uint32_t OldGPR = Dst.GPRMask;
          const uint16_t OldExtGPR = Dst.ExtGPRMask;
          const uint32_t OldXMM = Dst.XMMMask;
          const uint16_t OldExtVec = Dst.ExtVecMask;
          const bool OldNZCV = Dst.NZCV;
          const bool OldPF = Dst.PF;
          const bool OldAF = Dst.AF;
          Dst.GPRMask |= Src.GPRMask;
          Dst.ExtGPRMask |= Src.ExtGPRMask;
          Dst.XMMMask |= Src.XMMMask;
          Dst.ExtVecMask |= Src.ExtVecMask;
          Dst.NZCV = Dst.NZCV || Src.NZCV;
          Dst.PF = Dst.PF || Src.PF;
          Dst.AF = Dst.AF || Src.AF;
          if (Dst.GPRMask != OldGPR || Dst.ExtGPRMask != OldExtGPR || Dst.XMMMask != OldXMM ||
              Dst.ExtVecMask != OldExtVec || Dst.NZCV != OldNZCV || Dst.PF != OldPF || Dst.AF != OldAF) {
            Changed = true;
          }
        }
      }
    }
    if (Blocks.size() >= 16 && GuestMemOpCount >= 32) {
      const uint32_t N = static_cast<uint32_t>(Blocks.size());
      struct SccScratch {
        // Z2 W567: Flat CSR reverse CFG (eliminates per-block heap vectors in Kosaraju SCC).
        fextl::vector<uint32_t> RevSuccOff;
        fextl::vector<uint32_t> RevSuccCursor;
        fextl::vector<uint32_t> RevSuccData;
        fextl::vector<uint8_t> Visited;
        fextl::vector<uint32_t> Order;
        fextl::vector<std::pair<uint32_t, uint32_t>> Stack;
        fextl::vector<int32_t> Comp;
        fextl::vector<uint32_t> CompSize;
        fextl::vector<uint32_t> Work;
      };
      thread_local SccScratch Scratch;
      auto& RevSuccOff = Scratch.RevSuccOff;
      auto& RevSuccCursor = Scratch.RevSuccCursor;
      auto& RevSuccData = Scratch.RevSuccData;
      RevSuccOff.assign(N + 1u, 0u);
      const size_t EdgeCount = ForwardSuccData.size();
      for (size_t SI = 0; SI < EdgeCount; ++SI) {
        ++RevSuccOff[ForwardSuccData[SI] + 1u];
      }
      for (uint32_t U = 0; U < N; ++U) {
        RevSuccOff[U + 1u] += RevSuccOff[U];
      }
      RevSuccData.resize(EdgeCount);
      RevSuccCursor.assign(RevSuccOff.begin(), RevSuccOff.begin() + N);
      for (uint32_t U = 0; U < N; ++U) {
        for (uint32_t SI = ForwardSuccOff[U], SE = ForwardSuccOff[U + 1u]; SI < SE; ++SI) {
          RevSuccData[RevSuccCursor[ForwardSuccData[SI]]++] = U;
        }
      }
      auto& Visited = Scratch.Visited;
      Visited.assign(N, 0);
      auto& Order = Scratch.Order;
      Order.clear();
      if (Order.capacity() < N) {
        Order.reserve(N);
      }
      auto& Stack = Scratch.Stack;
      Stack.clear();
      for (uint32_t Start = 0; Start < N; ++Start) {
        if (Visited[Start]) {
          continue;
        }
        Visited[Start] = 1;
        Stack.emplace_back(Start, 0u);
        while (!Stack.empty()) {
          auto& [U, NextIdx] = Stack.back();
          const uint32_t S0 = ForwardSuccOff[U];
          const uint32_t Deg = ForwardSuccOff[U + 1u] - S0;
          if (NextIdx < Deg) {
            const uint32_t V = ForwardSuccData[S0 + NextIdx++];
            if (!Visited[V]) {
              Visited[V] = 1;
              Stack.emplace_back(V, 0u);
            }
          } else {
            Order.push_back(U);
            Stack.pop_back();
          }
        }
      }
      auto& Comp = Scratch.Comp;
      Comp.assign(N, -1);
      auto& CompSize = Scratch.CompSize;
      CompSize.clear();
      auto& Work = Scratch.Work;
      Work.clear();
      for (auto It = Order.rbegin(); It != Order.rend(); ++It) {
        const uint32_t Start = *It;
        if (Comp[Start] >= 0) {
          continue;
        }
        const int32_t Cid = static_cast<int32_t>(CompSize.size());
        uint32_t Size = 0;
        Comp[Start] = Cid;
        Work.push_back(Start);
        while (!Work.empty()) {
          const uint32_t U = Work.back();
          Work.pop_back();
          ++Size;
          for (uint32_t RI = RevSuccOff[U], RE = RevSuccOff[U + 1u]; RI < RE; ++RI) {
            const uint32_t V = RevSuccData[RI];
            if (Comp[V] < 0) {
              Comp[V] = Cid;
              Work.push_back(V);
            }
          }
        }
        CompSize.push_back(Size);
      }
      uint32_t LoopBlockCount = 0;
      uint32_t LoopMemOpCount = 0;
      for (uint32_t Bi = 0; Bi < N; ++Bi) {
        bool SelfEdge = (Blocks[Bi].SelfLoopBranch != nullptr);
        if (!SelfEdge) {
          for (uint32_t SI = ForwardSuccOff[Bi], SE = ForwardSuccOff[Bi + 1u]; SI < SE; ++SI) {
            if (ForwardSuccData[SI] == Bi) {
              SelfEdge = true;
              break;
            }
          }
        }
        const bool InLoop = (CompSize[Comp[Bi]] > 1) || SelfEdge;
        BlockInLoop[Bi] = InLoop;
        if (InLoop) {
          ++LoopBlockCount;
          LoopMemOpCount += BlockMemOpCount[Bi];
        }
      }
      DisableMegaSccMru = (LoopBlockCount >= 48 && LoopMemOpCount >= 120);
    }
  }

  uint32_t ExternalExitFunctionCount = 0;
  bool AllExternalSameConst = true;
  std::optional<uint64_t> SharedConstExitRIP;
  thread_local fextl::vector<uint64_t> SharedDistinctConstRIPs;
  if (SharedDistinctConstRIPs.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<uint64_t>().swap(SharedDistinctConstRIPs);
  }
  SharedDistinctConstRIPs.clear();
  bool SharedHasDynamicExit = false;
  auto IsInternalEntryRIP = [&](uint64_t RIP) noexcept -> bool {
    return std::any_of(EntryPointTargets.begin(), EntryPointTargets.end(),
                       [RIP](const auto& Target) { return Target.GuestRIP == RIP; });
  };
  for (const auto& OptRIP : ExitConstRIPs) {
    if (!CheckTF && !WritesCsIdx && OptRIP.has_value() && IsInternalEntryRIP(*OptRIP)) {
      continue;
    }
    ++ExternalExitFunctionCount;
    if (OptRIP.has_value()) {
      if (!SharedConstExitRIP.has_value()) {
        SharedConstExitRIP = *OptRIP;
      } else if (*SharedConstExitRIP != *OptRIP) {
        AllExternalSameConst = false;
      }
      const bool BypassedDirect =
        GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx &&
        (*OptRIP == GuestEntry || SystemImports.FindDirectModuleTarget(*OptRIP).has_value());
      if (!BypassedDirect &&
          std::find(SharedDistinctConstRIPs.begin(), SharedDistinctConstRIPs.end(), *OptRIP) == SharedDistinctConstRIPs.end()) {
        SharedDistinctConstRIPs.push_back(*OptRIP);
      }
    } else {
      AllExternalSameConst = false;
      SharedHasDynamicExit = true;
    }
  }
  if (!AllExternalSameConst) {
    SharedConstExitRIP.reset();
  }
  WasmImportTracker ImportTracker;
  ImportTracker.IdentityMode = SystemImports.DirectFunctionBaseIndex.has_value();
  WasmFastMemTracker FastMem;
  // H2 W260: Keep FastMem helpers module-internal inside tight internal-loop
  // regions (HasExplicitLoopBackEdge && !DisableMegaSccMru) so V8 TurboFan
  // can inline Load*/Store*/Probe* instead of emitting cross-instance calls
  // to env.WafexFastMem* (recovering +6%..+21.9% on w32/w64 memory & C loops
  // while preserving hoisting on all non-loop blocks and mega-SCC regions).
  uint32_t TotalLeafGuestInsns = 0;
  uint32_t TotalLeafMemOps = 0;
  if (HasReturnExit && !AnyBlockHasComplexExit && !HasExplicitLoopBackEdge) {
    for (size_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      TotalLeafGuestInsns += BlockGuestInsnCount[Bi];
      TotalLeafMemOps += BlockMemOpCount[Bi];
    }
  }
  // C3-w113 / H3-w204: keep FastMem helpers module-internal on short RET-terminated
  // leaf blocks (e.g. qsort cmp_u32) so V8 inlines Load/Store and C3-w110 sinks 4160/4168.
  const bool IsShortRetLeaf =
    HasReturnExit && !AnyBlockHasComplexExit &&
    TotalLeafGuestInsns <= 16u && TotalLeafMemOps >= 2u;
  // C3-w119 unified: C3-w113 IsShortRetLeaf + H2-w287a HasExternalBackwardLoopEdge +
  // C3-w117 DistinctFastMemKinds <= 2 (all guarded by !DisableMegaSccMru).
  const bool IsExtBackwardLoopLocal =
    HasExternalBackwardLoopEdge && !AnyBlockHasComplexExit &&
    !CheckTF && !WritesCsIdx && Blocks.size() <= 8 && GuestMemOpCount <= 8;
  const uint32_t DistinctFastMemKinds = static_cast<uint32_t>(std::popcount(DistinctFastMemKindMask));
  const bool IsLowKindLocalFastMem =
    !AnyBlockHasComplexExit && !CheckTF && !WritesCsIdx &&
    DistinctFastMemKinds >= 1u && DistinctFastMemKinds <= 2u;
  const bool PreferLocalFastMemHelpers =
    (HasExplicitLoopBackEdge || IsShortRetLeaf || IsExtBackwardLoopLocal || IsLowKindLocalFastMem) &&
    !DisableMegaSccMru;
  uint32_t SelectiveLocalFastMemMask = 0;
  if (SystemImports.HoistFastMemHelpers && SystemImports.HoistFastMemImportBase &&
      GuestAddressSize != IR::OpSize::i32Bit && !PreferLocalFastMemHelpers) {
    // Only hoist 64-bit page-cache FastMem helpers in compact import mode
    // (matching the 12 static exports of runtime/fastmem-helpers-wasm.mjs).
    FastMem.HoistTracker = &ImportTracker;
    FastMem.HoistImportBase = *SystemImports.HoistFastMemImportBase;
    // H1-w301: In multi-kind blocks that miss PreferLocalFastMemHelpers, keep
    // any scalar/128-bit Load/Store kind used >= 2x module-internal (sinkable via
    // C3-w110) while leaving 1-use cold kinds and Probe* helpers external.
    if (!DisableMegaSccMru && !CheckTF && !WritesCsIdx) {
      for (uint32_t K = 0; K < FastMemKindUseCount.size(); ++K) {
        if (FastMemKindUseCount[K] >= 2u) {
          SelectiveLocalFastMemMask |= (1u << K);
        }
      }
    }
  }
  ScopedSelectiveLocalFastMemMask SelectiveFastMemScope(SelectiveLocalFastMemMask);
  // A region can follow a large import table or earlier regions. Each
  // FastMem kind occurs at most once, plus two shared probes, tail and cold RET.
  constexpr uint32_t MaxHelpers = static_cast<uint32_t>(WasmFastMemKind::Count) + 4u;
  const uint32_t DirectBase = SystemImports.DirectFunctionBaseIndex.value_or(0);
  Require(DirectBase <= UINT32_MAX - MaxHelpers, "Wasm function index overflow");
  if (PhaseProf) {
    ProfT3 = PhaseProfileNowNs();
    PhaseProf->IrCfgSccLocalsNs += ProfT3 - ProfT2;
  }
  const size_t EstimatedBodyReserve =
    std::min<size_t>(std::max<size_t>(Locals.size() * 2 + 2048, Blocks.size() * 768 + 2048), 131072);
  thread_local CodeEmitter::FunctionEmitter ReusableFunction;
  ReusableFunction.Reset(1, Locals, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse,
                         DirectBase + MaxHelpers, EstimatedBodyReserve);
  auto& Function = ReusableFunction;
  if (SystemImports.UseMem32Table32) {
    Function.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
    Function.EnableCachedI32Param(WasmStateParameter);
  }
  const uint64_t ProfFnCtorEnd = PhaseProf ? PhaseProfileNowNs() : 0;
  if (PhaseProf) {
    PhaseProf->IrFnCtorOnlyNs += ProfFnCtorEnd - ProfT3;
  }

  // Z2 W535: Single L1-resident op classification table replacing 4 switches
  // (IsRegisterOnlyOp 66 cases, IsPureReadLoadOp 4 cases, ReadsNZCV 13 cases, WritesNZCV 9 cases).
  enum DefUseOpFlag : uint8_t {
    kDuRegOnly = 1u << 0,
    kDuPureLoad = 1u << 1,
    kDuReadNZCV = 1u << 2,
    kDuWriteNZCV = 1u << 3,
    kDuMetaSkip = 1u << 4,
  };
  static constexpr auto kDefUseOpFlags = []() constexpr {
    std::array<uint8_t, kTgpTableSize> T {};
    auto Set = [&](IR::IROps Op, uint8_t F) constexpr {
      const size_t Idx = static_cast<size_t>(Op);
      if (Idx < kTgpTableSize) {
        T[Idx] |= F;
      }
    };
    const IR::IROps RegOnlyOps[] = {
      IR::IROps::OP_CONSTANT, IR::IROps::OP_INLINECONSTANT, IR::IROps::OP_INLINEENTRYPOINTOFFSET,
      IR::IROps::OP_ENTRYPOINTOFFSET, IR::IROps::OP_ADD, IR::IROps::OP_SUB,
      IR::IROps::OP_ADDWITHFLAGS, IR::IROps::OP_SUBWITHFLAGS, IR::IROps::OP_ADDNZCV,
      IR::IROps::OP_SUBNZCV, IR::IROps::OP_ADDSHIFT, IR::IROps::OP_SUBSHIFT,
      IR::IROps::OP_AND, IR::IROps::OP_OR, IR::IROps::OP_XOR,
      IR::IROps::OP_ANDN, IR::IROps::OP_ANDWITHFLAGS, IR::IROps::OP_TESTNZ,
      IR::IROps::OP_TESTZ, IR::IROps::OP_LSHL, IR::IROps::OP_LSHR,
      IR::IROps::OP_ASHR, IR::IROps::OP_ROR, IR::IROps::OP_NEG,
      IR::IROps::OP_NOT, IR::IROps::OP_MUL, IR::IROps::OP_UMUL,
      IR::IROps::OP_WASMMADD, IR::IROps::OP_WASMADDRSCALEADD, IR::IROps::OP_WASMBITFIELDANDSHIFT,
      IR::IROps::OP_WASMROTXOR, IR::IROps::OP_WASMXORMUL, IR::IROps::OP_WASMMASKALU,
      IR::IROps::OP_WASMSHIFTALU, IR::IROps::OP_WASMBITSELECT, IR::IROps::OP_WASMEXTENDALU,
      IR::IROps::OP_WASMMINMAX, IR::IROps::OP_WASMABS, IR::IROps::OP_WASMTHREEWAYCMP,
      IR::IROps::OP_BFE, IR::IROps::OP_SBFE, IR::IROps::OP_BFI,
      IR::IROps::OP_SELECT, IR::IROps::OP_NZCVSELECT, IR::IROps::OP_LOADREGISTER,
      IR::IROps::OP_STOREREGISTER, IR::IROps::OP_LOADPF, IR::IROps::OP_STOREPF,
      IR::IROps::OP_LOADAF, IR::IROps::OP_STOREAF, IR::IROps::OP_LOADNZCV,
      IR::IROps::OP_STORENZCV, IR::IROps::OP_ADC, IR::IROps::OP_SBB,
      IR::IROps::OP_ADCZERO, IR::IROps::OP_ADCWITHFLAGS, IR::IROps::OP_SBBWITHFLAGS,
      IR::IROps::OP_ADCZEROWITHFLAGS, IR::IROps::OP_ADCNZCV, IR::IROps::OP_SBBNZCV,
      IR::IROps::OP_SHIFTFLAGS, IR::IROps::OP_ROTATEFLAGS, IR::IROps::OP_RMWHANDLE,
    };
    for (auto Op : RegOnlyOps) Set(Op, kDuRegOnly);
    for (auto Op : {IR::IROps::OP_LOADMEM, IR::IROps::OP_LOADMEMTSO,
                    IR::IROps::OP_WASMLOADMEM, IR::IROps::OP_WASMLOADMEMTSO}) {
      Set(Op, kDuPureLoad);
    }
    for (auto Op : {IR::IROps::OP_LOADNZCV, IR::IROps::OP_SELECT, IR::IROps::OP_NZCVSELECT,
                    IR::IROps::OP_ADC, IR::IROps::OP_SBB, IR::IROps::OP_ADCZERO,
                    IR::IROps::OP_ADCWITHFLAGS, IR::IROps::OP_SBBWITHFLAGS,
                    IR::IROps::OP_ADCZEROWITHFLAGS, IR::IROps::OP_ADCNZCV,
                    IR::IROps::OP_SBBNZCV, IR::IROps::OP_SHIFTFLAGS,
                    IR::IROps::OP_ROTATEFLAGS}) {
      Set(Op, kDuReadNZCV);
    }
    for (auto Op : {IR::IROps::OP_STORENZCV, IR::IROps::OP_ADDWITHFLAGS, IR::IROps::OP_SUBWITHFLAGS,
                    IR::IROps::OP_ADDNZCV, IR::IROps::OP_SUBNZCV, IR::IROps::OP_ANDWITHFLAGS,
                    IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ}) {
      Set(Op, kDuWriteNZCV);
    }
    for (auto Op : {IR::IROps::OP_BEGINBLOCK, IR::IROps::OP_GUESTOPCODE,
                    IR::IROps::OP_INVALIDATEFLAGS}) {
      Set(Op, kDuMetaSkip);
    }
    return T;
  }();
  // Keep IsRegisterOnlyOp callable by MruPlans matching below.
  const auto IsRegisterOnlyOp = [](IR::IROps Op) noexcept -> bool {
    return (kDefUseOpFlags[static_cast<size_t>(Op)] & kDuRegOnly) != 0u;
  };

  // Z2 W544: Single L1-resident op metadata table replacing out-of-line
  // IR::GetRAArgs() and IR::GetHasDest() calls inside fn_pro/defuse.
  static const auto kDefUseExtra = []() {
    std::array<uint8_t, kTgpTableSize> T {};
    for (size_t I = 0; I < static_cast<size_t>(IR::IROps::OP_LAST) && I < kTgpTableSize; ++I) {
      const auto Op = static_cast<IR::IROps>(I);
      const uint8_t Args = static_cast<uint8_t>(std::min<uint8_t>(IR::GetRAArgs(Op), 15u));
      const uint8_t HasD = (IR::GetHasDest(Op) || Op == IR::IROps::OP_STOREREGISTER) ? 0x10u : 0u;
      T[I] = static_cast<uint8_t>(Args | HasD);
    }
    return T;
  }();
  // Prune dead prologue loads for single-entry functions: any register or flag
  // unconditionally defined in the entry block before any read and before any
  // instruction that can fault, branch, or access memory/context does not need
  // to be loaded from Frame->State at block entry.
  GuestRegisterMask RestoreRegisters = UsedRegisters;
  uint32_t DeferredGPRDefBeforeUse = 0u;
  if (GuestEntries.size() == 1 && !CheckTF) {
    GuestRegisterMask SeenRead {0u, false, false, false, 0u};
    GuestRegisterMask DefBeforeUse {0u, false, false, false, 0u};
    bool PassedPureReadLoad = false;
    auto MarkDefIfUnread = [&](IR::PhysicalRegister Reg, IR::OpSize Size) {
      if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < GuestGPRCount) {
        // Only full 32-bit (zero-extending) or 64-bit writes kill all 64 bits of a GPR.
        if (Size != IR::OpSize::i32Bit && Size != IR::OpSize::i64Bit) {
          return;
        }
        const uint32_t Bit = 1u << Reg.Reg;
        if ((SeenRead.GPRMask & Bit) == 0) {
          if (PassedPureReadLoad) {
            if ((DefBeforeUse.GPRMask & Bit) == 0) {
              DeferredGPRDefBeforeUse |= Bit;
            }
          } else {
            DefBeforeUse.GPRMask |= Bit;
          }
        }
      } else if (Reg.AsRegClass() == IR::RegClass::FPRFixed && Reg.Reg < XMMRegisterCount) {
        // Only full 128/256-bit writes kill an entire XMM register.
        if (Size != IR::OpSize::i128Bit && Size != IR::OpSize::i256Bit) {
          return;
        }
        const uint32_t Bit = 1u << Reg.Reg;
        if ((SeenRead.XMMMask & Bit) == 0) {
          DefBeforeUse.XMMMask |= Bit;
        }
      }
    };
    for (auto [CodeNode, IROp] : BlockFullOps(EntryBlockIndex)) {
      const uint8_t DuF = kDefUseOpFlags[static_cast<size_t>(IROp->Op)];
      // H2-w283 / H3-w206: Skip pure metadata markers that previously caused
      // this loop to break on iteration 0 (OP_GUESTOPCODE) of every guest block.
      if (DuF & kDuMetaSkip) {
        continue;
      }
      if (IROp->Op == IR::IROps::OP_RMWHANDLE) {
        break;
      }
      std::optional<uint32_t> ExtLoadIdx;
      std::optional<uint32_t> ExtStoreIdx;
      std::optional<uint32_t> ExtVecLoadIdx;
      std::optional<uint32_t> ExtVecStoreIdx;
      if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
        if (CacheExtGPR && Load->Class == IR::RegClass::GPR) {
          ExtLoadIdx = TryGetExtGPRIndex(Load->Offset, IROp->Size);
        } else if (CacheExtVec && Load->Class == IR::RegClass::FPR) {
          ExtVecLoadIdx = TryGetExtVecIndex(Load->Offset, IROp->Size);
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
        const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
        if (CacheExtGPR && Store->Class == IR::RegClass::GPR) {
          ExtStoreIdx = TryGetExtGPRIndex(Store->Offset, IROp->Size);
        } else if (CacheExtVec && Store->Class == IR::RegClass::FPR) {
          ExtVecStoreIdx = TryGetExtVecIndex(Store->Offset, IROp->Size);
        }
      }
      const bool IsPureLoad = (DuF & kDuPureLoad) != 0u;
      if (!(DuF & kDuRegOnly) && IROp->Op != IR::IROps::OP_COPY &&
          !IsPureLoad &&
          !ExtLoadIdx.has_value() && !ExtStoreIdx.has_value() &&
          !ExtVecLoadIdx.has_value() && !ExtVecStoreIdx.has_value()) {
        break;
      }
      if (IsPureLoad) {
        PassedPureReadLoad = true;
      }
      if (PassedPureReadLoad && (ExtLoadIdx.has_value() || ExtStoreIdx.has_value() ||
                                 ExtVecLoadIdx.has_value() || ExtVecStoreIdx.has_value())) {
        break;
      }
      // First mark all inputs read by this op.
      const uint8_t DuEx = kDefUseExtra[static_cast<size_t>(IROp->Op)];
      const uint8_t NumArgs = static_cast<uint8_t>(DuEx & 0x0Fu);
      for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
        const auto Arg = IROp->Args[ArgIdx];
        if (Arg.IsInvalid()) continue;
        if (Arg.IsImmediate()) {
          MarkPhysicalRegisterInto(SeenRead, IR::PhysicalRegister(Arg));
        } else {
          const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
          if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
            MarkPhysicalRegisterInto(SeenRead, IR::PhysicalRegister(IR.GetNode(Arg)));
          }
        }
      }
      if (ExtLoadIdx.has_value()) {
        SeenRead.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtLoadIdx);
      }
      if (ExtVecLoadIdx.has_value()) {
        SeenRead.ExtVecMask |= static_cast<uint16_t>(1u << *ExtVecLoadIdx);
      }
      if (IROp->Op == IR::IROps::OP_LOADREGISTER) {
        const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
        if (Op->Class == IR::RegClass::GPR && Op->Reg < GuestGPRCount) {
          SeenRead.GPRMask |= (1u << Op->Reg);
        } else if ((Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) && Op->Reg < XMMRegisterCount) {
          SeenRead.XMMMask |= (1u << Op->Reg);
        }
      } else if (IROp->Op == IR::IROps::OP_LOADPF) {
        SeenRead.PF = true;
      } else if (IROp->Op == IR::IROps::OP_LOADAF) {
        SeenRead.AF = true;
      } else if (DuF & kDuReadNZCV) {
        SeenRead.NZCV = true;
      }
      // Then mark unconditional definitions that have not yet been read.
      if ((DuEx & 0x10u) != 0u) {
        MarkDefIfUnread(IR::PhysicalRegister(CodeNode), IROp->Size);
      }
      if (PassedPureReadLoad) {
        continue;
      }
      if (ExtStoreIdx.has_value()) {
        const uint16_t Bit = static_cast<uint16_t>(1u << *ExtStoreIdx);
        if ((SeenRead.ExtGPRMask & Bit) == 0) {
          DefBeforeUse.ExtGPRMask |= Bit;
        }
      }
      if (ExtVecStoreIdx.has_value()) {
        const uint16_t Bit = static_cast<uint16_t>(1u << *ExtVecStoreIdx);
        if ((SeenRead.ExtVecMask & Bit) == 0) {
          DefBeforeUse.ExtVecMask |= Bit;
        }
      }
      if (IROp->Op == IR::IROps::OP_STOREPF) {
        if (!SeenRead.PF) DefBeforeUse.PF = true;
      } else if (IROp->Op == IR::IROps::OP_STOREAF) {
        if (!SeenRead.AF) DefBeforeUse.AF = true;
      } else if (DuF & kDuWriteNZCV) {
        if (!SeenRead.NZCV) DefBeforeUse.NZCV = true;
      }
    }
    RestoreRegisters.GPRMask &= ~DefBeforeUse.GPRMask;
    RestoreRegisters.ExtGPRMask &= ~DefBeforeUse.ExtGPRMask;
    RestoreRegisters.XMMMask &= ~DefBeforeUse.XMMMask;
    RestoreRegisters.ExtVecMask &= ~DefBeforeUse.ExtVecMask;
    if (DefBeforeUse.PF) RestoreRegisters.PF = false;
    if (DefBeforeUse.AF) RestoreRegisters.AF = false;
    if (DefBeforeUse.NZCV) RestoreRegisters.NZCV = false;
  }

  const bool HasInternalLoop =
    std::any_of(NeedsLoopBudgetCheck.begin(), NeedsLoopBudgetCheck.end(), [](bool Needed) { return Needed; });
  if (HasInternalLoop) {
    // C3-w172: Limit cold-reload prologue pruning to loop-free single-entry blocks.
    DeferredGPRDefBeforeUse = 0u;
  }
  const bool ExactInsnBudgetMode =
    SystemImports.ResolveTailTarget.has_value() ||
    (!SystemImports.DirectFlatGuestMemory && SystemImports.EnableMultiblock && !SystemImports.ElideStraightlineBudgetCheck);
  // H1-w272: Keep cooperative dispatch budget in WasmBudgetLocal across ALL
  // multi-BB ExactInsnBudgetMode blocks (not only internal loops), eliminating
  // per-BB linear-memory load/store/reload traffic on Offset 4112 in acyclic
  // multi-BB blocks (e.g. _sre.c op handlers, _json.so, libc).
  // C3-w116: Extend HasLocalBudget to single-block ExactInsnBudgetMode functions
  // (e.g. py_re_sre_op1, py_unicode_utf8) to drop redundant `i32.load 4112` exit reloads.
  const bool HasLocalBudget =
    (HasInternalLoop || ExactInsnBudgetMode) &&
    !HasStringMemOp && (EntryPointTargets.size() <= 64 || (HasInlineableSyscall && EntryPointTargets.size() <= 96));

  auto EmitPrologueBudgetYield = [&]() {
    constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    if (GuestEntries.size() == 1) {
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(std::bit_cast<int64_t>(GuestEntry));
      Require(Function.I64Store(RIPOffset, 3), "Wasm64 prologue could not store dispatch-budget guest RIP");
    }
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  };
  auto EmitPrologueWriterPoll = [&](uint32_t BudgetValLocal, bool SkipZeroCheck = false) {
    if (SystemImports.OmitDirectModuleEpochCheck) {
      if (!SkipZeroCheck) {
        Function.LocalGet(BudgetValLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }
      return;
    }
    // Poll Budget == 0 and WriterStatePtr together once every 256 block entries.
    // Budget == 0 implies (Budget & 255) == 0, so the common 255/256 path skips both checks.
    Function.LocalGet(BudgetValLocal);
    Function.I64Const(255);
    Function.I64And();
    Function.I64Eqz();
    Function.IfUnlikely();
      // C3-w116: Skip duplicate budget == 0 check when PrologueBudgetMin > 0 already verified >= 1.
      if (!SkipZeroCheck) {
        Function.LocalGet(BudgetValLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }

      constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(WriterStatePtrOffset), "Wasm64 prologue could not load WriterStatePtr");
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(0), "Wasm64 prologue could not load WriterState");
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      Function.End();
    Function.End();
  };

  auto EmitPrologueWriterPollI32 = [&](uint32_t BudgetValLocal, bool SkipZeroCheck = false) {
    if (SystemImports.OmitDirectModuleEpochCheck) {
      if (!SkipZeroCheck) {
        Function.LocalGet(BudgetValLocal);
        Function.I32Eqz();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }
      return;
    }
    Function.LocalGet(BudgetValLocal);
    Function.I32Const(255);
    Function.I32And();
    Function.I32Eqz();
    Function.IfUnlikely();
      // C3-w116: Skip duplicate budget == 0 check when PrologueBudgetMin > 0 already verified >= 1.
      if (!SkipZeroCheck) {
        Function.LocalGet(BudgetValLocal);
        Function.I32Eqz();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }

      constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(WriterStatePtrOffset), "Wasm64 prologue could not load WriterStatePtr");
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(0), "Wasm64 prologue could not load WriterState");
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      Function.End();
    Function.End();
  };

  // For single-entry blocks containing an interior loop header (e.g. repnz scasb /
  // repe cmpsb), defer the single budget decrement to EmitDispatchBudgetCheck at the
  // loop header so budget=1 guarantees at least one iteration of forward progress
  // instead of decrementing 1->0 in the prologue and 0->-1 before executing any work.
  const bool HasSingleEntryLoopCheck =
    GuestEntries.size() == 1 && (NeedsLoopBudgetCheck[EntryBlockIndex] || AnyRawInteriorBackedge);
  bool AnyCycleOrLoopBudgetCheck = AnyRawInteriorBackedge;
  if (!AnyCycleOrLoopBudgetCheck && SystemImports.ElideStraightlineBudgetCheck) {
    for (size_t I = 0; I < Blocks.size(); ++I) {
      if (NeedsLoopBudgetCheck[I] || Blocks[I].SelfLoopBranch != nullptr) {
        AnyCycleOrLoopBudgetCheck = true;
        break;
      }
    }
  }
  // Uniform invariant for ALL ResolveTailTarget blocks (straight-line, multi-BB
  // diamonds, and internal loops): ZERO prologue decrement; check budget < EntryBBInsns
  // before execution and charge exact BB guest instruction count at BB exit.
  // H1-w239d: Also enable exact per-BB guest-instruction budget accounting in
  // Mode 2 (external memory without ResolveTailTarget and without explicit
  // straight-line elision) so Mode 0 == Mode 2 == Mode 3 retired parity holds.

  // H1-w278 (C3-w83b): For single-entry strictly acyclic ExactInsnBudgetMode
  // regions, compute MaxPathInsns via reverse-topological DP and check
  // budget < MaxPathInsns once in the entry prologue so all interior acyclic
  // EmitDispatchBudgetCheck compare+branches can be elided with zero chance of
  // uint32_t budget underflow and identical EmitChargeCurrentBlockBudget /
  // fault SnapshotRip semantics.
  const uint32_t EntryBBInsns = GuestEntries.size() == 1 ? BlockGuestInsnCount[EntryBlockIndex] : 0u;
  bool HoistAcyclicMaxPathBudget = false;
  uint32_t MaxPathInsns = EntryBBInsns;
  if (ExactInsnBudgetMode && !CheckTF && GuestEntries.size() == 1 &&
      !HasSingleEntryLoopCheck && !AnyCycleOrLoopBudgetCheck &&
      Blocks.size() > 1 && !HasStringMemOp) {
    bool IsForwardDag = true;
    auto& MaxPathFrom = Scratch.MaxPathFrom;
    MaxPathFrom.assign(Blocks.size(), 0);
    for (size_t I = Blocks.size(); I-- > 0 && IsForwardDag;) {
      if (NeedsLoopBudgetCheck[I] || Blocks[I].SelfLoopBranch != nullptr) {
        IsForwardDag = false;
        break;
      }
      uint32_t BestSucc = 0;
      bool HasExplicitTerm = false;
      auto AddForwardEdge = [&](uint32_t TargetIdx) {
        if (TargetIdx <= I || TargetIdx >= Blocks.size()) {
          IsForwardDag = false;
          return;
        }
        if (MaxPathFrom[TargetIdx] > BestSucc) {
          BestSucc = MaxPathFrom[TargetIdx];
        }
      };
      // Z2 W549: O(1) precomputed terminator fast-path (BlockFullOps only as fallback for non-jump BreakTerm).
      auto HandleFwdTerm = [&](IR::Ref TermNode, IR::IROps Op) {
        if (Op == IR::IROps::OP_JUMP) {
          HasExplicitTerm = true;
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(TermNode);
          if (const int32_t T = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); T >= 0) {
            AddForwardEdge(static_cast<uint32_t>(T));
          } else {
            IsForwardDag = false;
          }
        } else if (Op == IR::IROps::OP_CONDJUMP) {
          HasExplicitTerm = true;
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(TermNode);
          const int32_t TT = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
          const int32_t TF = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
          if (TT >= 0 && TF >= 0) {
            AddForwardEdge(static_cast<uint32_t>(TT));
            AddForwardEdge(static_cast<uint32_t>(TF));
          } else {
            IsForwardDag = false;
          }
        } else if (Op == IR::IROps::OP_EXITFUNCTION) {
          HasExplicitTerm = true;
          if (UncondSucc[I].has_value()) {
            AddForwardEdge(*UncondSucc[I]);
          }
        }
      };
      const IR::IROps FastTermOp = Blocks[I].TermOp;
      if (FastTermOp == IR::IROps::OP_JUMP || FastTermOp == IR::IROps::OP_CONDJUMP ||
          FastTermOp == IR::IROps::OP_EXITFUNCTION) {
        HandleFwdTerm(Blocks[I].TermNode, FastTermOp);
      } else if (FastTermOp != IR::IROps::OP_DUMMY) {
        for (auto [CodeNode, IROp] : BlockFullOps(I)) {
          HandleFwdTerm(CodeNode, IROp->Op);
        }
      }
      if (!HasExplicitTerm && UncondSucc[I].has_value()) {
        AddForwardEdge(*UncondSucc[I]);
      } else if (!HasExplicitTerm && I + 1 < Blocks.size()) {
        AddForwardEdge(static_cast<uint32_t>(I + 1));
      }
      const uint32_t Total = BlockGuestInsnCount[I] + BestSucc;
      if (Total > 256u) {
        IsForwardDag = false;
        break;
      }
      MaxPathFrom[I] = Total;
    }
    if (IsForwardDag && MaxPathFrom[EntryBlockIndex] > 0) {
      HoistAcyclicMaxPathBudget = true;
      MaxPathInsns = MaxPathFrom[EntryBlockIndex];
    }
  }
  // H1-w297 (H3 W216 Safe Option B): For cyclic / multi-entry ExactInsnBudgetMode
  // regions, compute MaxAcyclicPathFromHeader over forward non-header edges only.
  // Each header (entry, loop back-edge target, self-loop, EntryPoint,
  // EntryPointTargets) checks budget < MaxPathFromHeader[H] once; dominated
  // interior non-header forward BBs (including GuestBlockBoundary-only BBs,
  // which are never valid external entries per line 6217) elide redundant
  // EmitDispatchBudgetCheck calls while keeping EmitChargeCurrentBlockBudget
  // exact at every BB exit.
  bool HoistCyclicHeaderBudget = false;
  // C3-w237: Reuse cyclic budget-header scratch across cold compiles.
  thread_local fextl::vector<uint8_t> IsBudgetHeader;
  thread_local fextl::vector<uint32_t> MaxPathFromHeader;
  if (!HoistAcyclicMaxPathBudget && ExactInsnBudgetMode && !CheckTF &&
      Blocks.size() > 1 && !HasStringMemOp) {
    IsBudgetHeader.assign(Blocks.size(), 0);
    for (size_t I = 0; I < Blocks.size(); ++I) {
      if ((GuestEntries.size() == 1 && I == EntryBlockIndex) ||
          NeedsLoopBudgetCheck[I] ||
          RawBackedgeTargets[I] ||
          Blocks[I].SelfLoopBranch != nullptr ||
          Blocks[I].Header->EntryPoint) {
        IsBudgetHeader[I] = 1;
      }
      if (Blocks[I].SelfLoopBranch != nullptr && I + 1 < Blocks.size()) {
        // DeferredTail self-loops only check BlockGuestInsnCount[I] on the
        // backedge (not MaxPathFromHeader[I]), so the fallthrough exit BB must
        // stay a budget header to prevent uint32_t underflow after loop exit.
        IsBudgetHeader[I + 1] = 1;
      }
    }
    for (const auto& Target : EntryPointTargets) {
      if (Target.BlockIndex < Blocks.size()) {
        IsBudgetHeader[Target.BlockIndex] = 1;
      }
    }
    bool ValidHeaderHoist = true;
    for (size_t I = 0; I < Blocks.size(); ++I) {
      if (IsBudgetHeader[I] &&
          !(Blocks[I].Header->EntryPoint || Blocks[I].Header->GuestBlockBoundary) &&
          BlockFirstMarkerRIP[I] == 0 && BlockOwnerRIP[I] == 0) {
        ValidHeaderHoist = false;
        break;
      }
    }
    MaxPathFromHeader.assign(Blocks.size(), 0);
    bool SavedAnyInteriorCheck = false;
    for (size_t I = Blocks.size(); I-- > 0 && ValidHeaderHoist;) {
      uint32_t BestSucc = 0;
      bool HasExplicitTerm = false;
      auto AddEdge = [&](uint32_t TargetIdx) {
        if (TargetIdx >= Blocks.size()) {
          ValidHeaderHoist = false;
          return;
        }
        if (IsBudgetHeader[TargetIdx]) {
          // Target performs its own header budget check upon entry.
          return;
        }
        if (TargetIdx <= I) {
          // Unexpected back-edge to a non-header block; bail conservatively.
          ValidHeaderHoist = false;
          return;
        }
        if (MaxPathFromHeader[TargetIdx] > BestSucc) {
          BestSucc = MaxPathFromHeader[TargetIdx];
        }
      };
      // Z2 W549: O(1) precomputed terminator fast-path (BlockFullOps only as fallback for non-jump BreakTerm).
      auto HandleHdrTerm = [&](IR::Ref TermNode, IR::IROps Op) {
        if (Op == IR::IROps::OP_JUMP) {
          HasExplicitTerm = true;
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(TermNode);
          if (const int32_t T = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); T >= 0) {
            AddEdge(static_cast<uint32_t>(T));
          } else {
            ValidHeaderHoist = false;
          }
        } else if (Op == IR::IROps::OP_CONDJUMP) {
          HasExplicitTerm = true;
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(TermNode);
          const int32_t TT = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
          const int32_t TF = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
          if (TT >= 0 && TF >= 0) {
            AddEdge(static_cast<uint32_t>(TT));
            AddEdge(static_cast<uint32_t>(TF));
          } else {
            ValidHeaderHoist = false;
          }
        } else if (Op == IR::IROps::OP_EXITFUNCTION) {
          HasExplicitTerm = true;
          if (UncondSucc[I].has_value()) {
            AddEdge(*UncondSucc[I]);
          }
        }
      };
      const IR::IROps FastTermOp = Blocks[I].TermOp;
      if (FastTermOp == IR::IROps::OP_JUMP || FastTermOp == IR::IROps::OP_CONDJUMP ||
          FastTermOp == IR::IROps::OP_EXITFUNCTION) {
        HandleHdrTerm(Blocks[I].TermNode, FastTermOp);
      } else if (FastTermOp != IR::IROps::OP_DUMMY) {
        for (auto [CodeNode, IROp] : BlockFullOps(I)) {
          HandleHdrTerm(CodeNode, IROp->Op);
        }
      }
      if (!HasExplicitTerm && UncondSucc[I].has_value()) {
        AddEdge(*UncondSucc[I]);
      } else if (!HasExplicitTerm && I + 1 < Blocks.size()) {
        AddEdge(static_cast<uint32_t>(I + 1));
      }
      const uint32_t Total = BlockGuestInsnCount[I] + BestSucc;
      if (Total > 256u) {
        ValidHeaderHoist = false;
        break;
      }
      MaxPathFromHeader[I] = Total;
      if (!IsBudgetHeader[I] && BlockGuestInsnCount[I] > 0) {
        SavedAnyInteriorCheck = true;
      }
    }
    if (ValidHeaderHoist && SavedAnyInteriorCheck) {
      HoistCyclicHeaderBudget = true;
    }
  }
  const uint32_t PrologueBudgetMin =
    HoistAcyclicMaxPathBudget ? MaxPathInsns
    : (HoistCyclicHeaderBudget && GuestEntries.size() == 1 ? MaxPathFromHeader[EntryBlockIndex] : EntryBBInsns);
  const uint64_t ProfDefUseEnd = PhaseProf ? PhaseProfileNowNs() : 0;
  if (PhaseProf) {
    PhaseProf->IrDefUseNs += ProfDefUseEnd - ProfFnCtorEnd;
  }
  const bool ElideAcyclicProlog =
    SystemImports.ElideStraightlineBudgetCheck &&
    !SystemImports.ResolveTailTarget.has_value() &&
    !HasLocalBudget &&
    !AnyCycleOrLoopBudgetCheck;
  if (ElideAcyclicProlog) {
    // Outer dispatcher (e.g. SnapshotDispatch.c !direct) already enforces
    // budget == 0 and poll between every bounded acyclic DAG region.
  } else if (ExactInsnBudgetMode) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    if (HasLocalBudget) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
      Function.LocalSet(WasmBudgetLocal);
      if (PrologueBudgetMin > 0 && !HasSingleEntryLoopCheck) {
        Function.LocalGet(WasmBudgetLocal);
        Function.I64Const(static_cast<int64_t>(PrologueBudgetMin));
        Function.I64LtU();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }
      if (!HasSingleEntryLoopCheck) {
        EmitPrologueWriterPoll(WasmBudgetLocal, /*SkipZeroCheck=*/PrologueBudgetMin > 0);
      }
    } else if (!HasSingleEntryLoopCheck) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
      Function.LocalSet(WasmNZCVLocal);
      if (PrologueBudgetMin > 0) {
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Const(static_cast<int32_t>(PrologueBudgetMin));
        Function.I32LtU();
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      }
      EmitPrologueWriterPollI32(WasmNZCVLocal, /*SkipZeroCheck=*/PrologueBudgetMin > 0);
    }
  } else if (HasLocalBudget) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
    if (!HasSingleEntryLoopCheck) {
      Function.LocalSet(WasmBudgetLocal);
      EmitPrologueWriterPoll(WasmBudgetLocal);
      Function.LocalGet(WasmBudgetLocal);
      Function.I64Const(1);
      Function.I64Sub();
      Function.LocalSet(WasmBudgetLocal);
    } else {
      Function.LocalSet(WasmBudgetLocal);
    }
  } else if (!HasSingleEntryLoopCheck) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
    Function.LocalSet(WasmNZCVLocal);
    EmitPrologueWriterPollI32(WasmNZCVLocal);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1);
    Function.I32Sub();
    Require(Function.I32Store(BudgetOffset), "Wasm64 prologue could not decrement cooperative dispatch budget");
  }

  const bool HasHoistedPageCache =
    !SystemImports.DirectFlatGuestMemory &&
    GuestAddressSize == IR::OpSize::i64Bit && HasPotentialGuestMem &&
    (SystemImports.MemoryLoad.has_value() || SystemImports.MemoryStore.has_value() ||
     SystemImports.MemoryAtomic.has_value());
  const bool HasX86Rsp = (UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RSP)) != 0;
  const bool HasX86Rbp = (UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RBP)) != 0;
  const bool HasX86StackPage =
    HasHoistedPageCache &&
    (HasX86Rsp || HasX86Rbp) &&
    EntryBlockHasStackPageOp &&
    StackPageOpCount >= 2;
  const bool HasX86RbpOnlyStackPage = HasX86StackPage && !HasX86Rsp;
  const bool HasArm64StackPage =
    !HasX86StackPage && HasHoistedPageCache && CacheExtGPR &&
    (UsedRegisters.ExtGPRMask & (1u << 15)) != 0 &&
    EntryBlockHasArm64StackPageOp &&
    Arm64StackPageOpCount >= 2;
  const bool HasHoistedStackPage = HasX86StackPage || HasArm64StackPage;
  const uint32_t StackBaseLocal =
    HasArm64StackPage ? (WasmExtGPRLocalBase + 15u)
    : HasX86RbpOnlyStackPage ? (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP)
                             : (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP);
  if (HasX86StackPage) {
    const uint32_t StackReg = HasX86RbpOnlyStackPage ? FEXCore::X86State::REG_RBP : FEXCore::X86State::REG_RSP;
    RestoreRegisters.GPRMask |= (1u << StackReg);
    DeferredGPRDefBeforeUse &= ~(1u << StackReg);
  } else if (HasArm64StackPage) {
    RestoreRegisters.ExtGPRMask |= (1u << 15);
  }
  RestoreRegisters.GPRMask &= ~DeferredGPRDefBeforeUse;
  const uint64_t ProfBudgetEnd = PhaseProf ? PhaseProfileNowNs() : 0;
  if (PhaseProf) {
    PhaseProf->IrBudgetEmitNs += ProfBudgetEnd - ProfDefUseEnd;
  }
  EmitRestoreGuestRegisters(Function, RestoreRegisters);
  if (HasHoistedPageCache) {
    constexpr uint32_t PageCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterEC);
    constexpr uint32_t SeqReadTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterECFillSRA);
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load, 3,
                                           PageCachePtrOffset, WasmPageCacheLocal, false),
            "Wasm64 prologue could not load PageCache pointer");
    Require(Function.EmitRestoreStateLocal(WasmStateParameter, CodeEmitter::Wasm::I64Load, 3,
                                           SeqReadTagOffset, WasmMemorySeqReadTagLocal, false),
            "Wasm64 prologue could not load MemorySeqReadTag");
  }
  if (HasHoistedStackPage) {
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmStackGuestPageLocal);
    Function.Block();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Eqz();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on null PageCache for stack page");
    Function.LocalGet(StackBaseLocal);
    Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
    Function.I64And();
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Const(WasmMemoryPageShift - Scale);
    Function.I64ShrU();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
    Function.I64And();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Add();
    // C1-w154: in w32 mode, wrap the stack-page TLB entry pointer ONCE for all 3 loads.
    if (SystemImports.UseMem32Table32) {
      Function.I32WrapI64();
      Function.LocalTee(WasmMemFastPtr32Local);
      Function.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I64});
    } else {
      Function.LocalTee(WasmScratchLocal1);
    }
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
            "Wasm64 prologue could not load stack page cache Perms");
    Function.I64Const(std::bit_cast<int64_t>(EpochMask | WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write));
    Function.I64And();
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    Function.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Write));
    Function.I64Or();
    Function.I64Ne();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on stack page perms");
    Function.LocalGet(SystemImports.UseMem32Table32 ? WasmMemFastPtr32Local : WasmScratchLocal1);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
            "Wasm64 prologue could not load stack page GuestPage");
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Ne();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on stack page GuestPage");
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalSet(WasmStackGuestPageLocal);
    Function.LocalGet(SystemImports.UseMem32Table32 ? WasmMemFastPtr32Local : WasmScratchLocal1);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
            "Wasm64 prologue could not load stack page HostDelta");
    Function.LocalSet(WasmStackHostDeltaLocal);
    if (SystemImports.UseMem32Table32) {
      Function.SetAddressMode(CodeEmitter::ModuleConfig {
          CodeEmitter::TableIndexWidth::I32,
          CodeEmitter::MemoryAddressWidth::I32});
    }
    Function.End();
  }
  const bool HasMruPageCache = HasHoistedPageCache && HasExplicitLoopBackEdge && !HasInlineableSyscall && !DisableMegaSccMru;
  auto ResolveRegBaseIn = [&](const std::array<uint32_t, 64>& RegBaseLocals, IR::OrderedNodeWrapper W) noexcept -> uint32_t {
    if (W.IsInvalid()) {
      return UINT32_MAX;
    }
    if (!W.IsImmediate()) {
      const auto* H = IR.GetOp<IR::IROp_Header>(W);
      if (H->Op == IR::IROps::OP_INLINECONSTANT || H->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
        return UINT32_MAX;
      }
    }
    const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
    if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Reg)) {
      if (*Slot < RegBaseLocals.size() && RegBaseLocals[*Slot] != UINT32_MAX) {
        return RegBaseLocals[*Slot];
      }
      return LocalForRegister(Reg);
    }
    return UINT32_MAX;
  };
  auto UpdateRegBaseLocal = [&](std::array<uint32_t, 64>& RegBaseLocals, IR::Ref Node, const IR::IROp_Header* Op) {
    switch (Op->Op) {
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        uint32_t Mapped = UINT32_MAX;
        if (CacheExtGPR && Load->Class == IR::RegClass::GPR) {
          if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, Op->Size)) {
            Mapped = WasmExtGPRLocalBase + *ExtIdx;
          }
        }
        RegBaseLocals[*Slot] = Mapped;
      }
      break;
    }
    case IR::IROps::OP_STOREREGISTER: {
      const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        RegBaseLocals[*Slot] = ResolveRegBaseIn(RegBaseLocals, Store->Value);
      }
      break;
    }
    case IR::IROps::OP_COPY: {
      const auto* Copy = IR.GetOp<IR::IROp_Copy>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        RegBaseLocals[*Slot] = ResolveRegBaseIn(RegBaseLocals, Copy->Source);
      }
      break;
    }
    case IR::IROps::OP_ADD:
    case IR::IROps::OP_SUB:
    case IR::IROps::OP_ADDSHIFT:
    case IR::IROps::OP_WASMADDRSCALEADD: {
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        uint32_t Mapped = UINT32_MAX;
        if (Op->Size == IR::OpSize::i64Bit) {
          const IR::OrderedNodeWrapper Src1 =
            Op->Op == IR::IROps::OP_ADD ? IR.GetOp<IR::IROp_Add>(Node)->Src1 :
            Op->Op == IR::IROps::OP_SUB ? IR.GetOp<IR::IROp_Sub>(Node)->Src1 :
            Op->Op == IR::IROps::OP_ADDSHIFT ? IR.GetOp<IR::IROp_AddShift>(Node)->Src1 :
                                               IR.GetOp<IR::IROp_WasmAddrScaleAdd>(Node)->Base;
          Mapped = ResolveRegBaseIn(RegBaseLocals, Src1);
          if (Mapped == UINT32_MAX && Op->Op == IR::IROps::OP_ADD) {
            Mapped = ResolveRegBaseIn(RegBaseLocals, IR.GetOp<IR::IROp_Add>(Node)->Src2);
          }
        }
        RegBaseLocals[*Slot] = Mapped;
      }
      break;
    }
    default:
      if (IR::GetHasDest(Op->Op)) {
        const IR::PhysicalRegister Dest(Node);
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
          RegBaseLocals[*Slot] = UINT32_MAX;
        }
      }
      break;
    }
  };
  auto AnalyzeBlockMruHints = [&](uint32_t Bi,
                                  std::array<uint32_t, 8>& StoreBaseLocals, uint32_t& StoreBaseCount,
                                  std::array<uint32_t, 8>& WriteSlot1Locals, uint32_t& WriteSlot1Count) {
    StoreBaseCount = 0;
    WriteSlot1Count = 0;
    std::array<uint32_t, 64> TmpRegBase {};
    TmpRegBase.fill(UINT32_MAX);
    auto RecordStoreBase = [&](IR::OrderedNodeWrapper Addr) noexcept {
      const uint32_t BaseLocal = ResolveRegBaseIn(TmpRegBase, Addr);
      if (BaseLocal == UINT32_MAX || (HasHoistedStackPage && BaseLocal == StackBaseLocal)) {
        return;
      }
      for (uint32_t I = 0; I < StoreBaseCount; ++I) {
        if (StoreBaseLocals[I] == BaseLocal) {
          return;
        }
      }
      if (StoreBaseCount < StoreBaseLocals.size()) {
        StoreBaseLocals[StoreBaseCount++] = BaseLocal;
        if ((StoreBaseCount & 1u) == 0u && WriteSlot1Count < WriteSlot1Locals.size()) {
          WriteSlot1Locals[WriteSlot1Count++] = BaseLocal;
        }
      }
    };
    for (const auto [Node, Op] : BlockFullOps(Bi)) {
      if (Op->Op == IR::IROps::OP_STOREMEM) {
        RecordStoreBase(IR.GetOp<IR::IROp_StoreMem>(Node)->Addr);
      } else if (Op->Op == IR::IROps::OP_STOREMEMTSO) {
        RecordStoreBase(IR.GetOp<IR::IROp_StoreMemTSO>(Node)->Addr);
      } else if (Op->Op == IR::IROps::OP_STOREMEMPAIR) {
        // H2-w375: Track SIMD/pair stores so dual-stream write loops enable HasDualWriteMru.
        RecordStoreBase(IR.GetOp<IR::IROp_StoreMemPair>(Node)->Addr);
      } else if (Op->Op == IR::IROps::OP_VSTORENONTEMPORAL) {
        // H2-w376: Track non-temporal vector stores for dual-write L0 MRU.
        RecordStoreBase(IR.GetOp<IR::IROp_VStoreNonTemporal>(Node)->Addr);
      } else if (Op->Op == IR::IROps::OP_VSTORENONTEMPORALPAIR) {
        RecordStoreBase(IR.GetOp<IR::IROp_VStoreNonTemporalPair>(Node)->Addr);
      } else {
        UpdateRegBaseLocal(TmpRegBase, Node, Op);
      }
    }
  };
  bool HasDualWriteMru = false;
  bool HasMultiPageBucketMru = false;
  bool HasQuadReadMru = false;
  std::array<uint32_t, 4> QuadReadMruBases {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
  std::array<uint32_t, 8> LoopStoreBaseLocals {};
  std::array<uint32_t, 8> LoopWriteSlot1Locals {};
  uint32_t LoopStoreBaseCount = 0;
  uint32_t LoopWriteSlot1Count = 0;
  if (HasMruPageCache) {
    // C3-w220: Chain sentinel init via local.tee to drop redundant local.get reloads (-4 B / -2 ops).
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalTee(WasmMruReadPageLocal);
    Function.LocalTee(WasmMruRead2PageLocal);
    Function.LocalSet(WasmMruWritePageLocal);
    // Z2 W569: Fuse HasMultiPageBucketMru scan into AnalyzeBlockMruHints (eliminating a full
    // extra IR.GetCode pass over every loop block) and record which blocks contain loads so
    // QuadReadMru skips load-free loop blocks cleanly (100% byte-exact).
    std::array<uint32_t, 8> TmpStoreBase {};
    uint32_t TmpStoreCount = 0;
    bool AnyLoopLoad = false;
    uint64_t LoopLoadMask = 0;
    std::array<uint32_t, 64> TmpRegBase {};
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if (!BlockInLoop[Bi]) {
        continue;
      }
      TmpStoreCount = 0;
      TmpRegBase.fill(UINT32_MAX);
      auto RecordStoreBase = [&](IR::OrderedNodeWrapper Addr) noexcept {
        const uint32_t BaseLocal = ResolveRegBaseIn(TmpRegBase, Addr);
        if (BaseLocal == UINT32_MAX || (HasHoistedStackPage && BaseLocal == StackBaseLocal)) {
          return;
        }
        for (uint32_t I = 0; I < TmpStoreCount; ++I) {
          if (TmpStoreBase[I] == BaseLocal) {
            return;
          }
        }
        if (TmpStoreCount < TmpStoreBase.size()) {
          TmpStoreBase[TmpStoreCount++] = BaseLocal;
        }
      };
      for (const auto [Node, Op] : BlockFullOps(Bi)) {
        if (Op->Op == IR::IROps::OP_VSTORENONTEMPORAL || Op->Op == IR::IROps::OP_VSTORENONTEMPORALPAIR) {
          HasMultiPageBucketMru = true;
          break;
        }
        if (Op->Op == IR::IROps::OP_LOADMEM || Op->Op == IR::IROps::OP_LOADMEMTSO ||
            Op->Op == IR::IROps::OP_WASMLOADMEM || Op->Op == IR::IROps::OP_WASMLOADMEMTSO ||
            Op->Op == IR::IROps::OP_LOADMEMPAIR || Op->Op == IR::IROps::OP_VLOADNONTEMPORAL) {
          AnyLoopLoad = true;
          if (Bi < 64u) {
            LoopLoadMask |= (1ULL << Bi);
          }
        }
        if (Op->Op == IR::IROps::OP_STOREMEM) {
          RecordStoreBase(IR.GetOp<IR::IROp_StoreMem>(Node)->Addr);
        } else if (Op->Op == IR::IROps::OP_STOREMEMTSO) {
          RecordStoreBase(IR.GetOp<IR::IROp_StoreMemTSO>(Node)->Addr);
        } else if (Op->Op == IR::IROps::OP_STOREMEMPAIR) {
          RecordStoreBase(IR.GetOp<IR::IROp_StoreMemPair>(Node)->Addr);
        } else {
          UpdateRegBaseLocal(TmpRegBase, Node, Op);
        }
      }
      if (HasMultiPageBucketMru) {
        break;
      }
      for (uint32_t I = 0; I < TmpStoreCount; ++I) {
        const uint32_t Base = TmpStoreBase[I];
        bool Seen = false;
        for (uint32_t J = 0; J < LoopStoreBaseCount; ++J) {
          if (LoopStoreBaseLocals[J] == Base) {
            Seen = true;
            break;
          }
        }
        if (!Seen && LoopStoreBaseCount < LoopStoreBaseLocals.size()) {
          LoopStoreBaseLocals[LoopStoreBaseCount++] = Base;
          if ((LoopStoreBaseCount & 1u) == 0u && LoopWriteSlot1Count < LoopWriteSlot1Locals.size()) {
            LoopWriteSlot1Locals[LoopWriteSlot1Count++] = Base;
          }
        }
      }
    }
    if (HasMultiPageBucketMru) {
      // C3-w220: Single sentinel load chained via local.tee (-8 B / -4 ops on 5-slot bucket init).
      Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
      Function.LocalTee(WasmMruWrite2PageLocal);
      Function.LocalTee(WasmMruWrite3PageLocal);
      Function.LocalTee(WasmMruWrite4PageLocal);
      Function.LocalTee(WasmMruRead3PageLocal);
      Function.LocalSet(WasmMruRead4PageLocal);
    } else {
      HasDualWriteMru = (LoopStoreBaseCount >= 2);
      if (HasDualWriteMru) {
        Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
        Function.LocalSet(WasmMruWrite2PageLocal);
      }
      // Phase 2A (H1 W260): Zero-trip-safe 4-slot lazy per-base read-page MRU.
      // When a loop reads from >= 3 distinct non-stack base pointers (e.g. libz
      // longest_match reading s->prev, s->window, match, scan), assign each base
      // its own lazily-populated read MRU local pair (WasmMruRead1..4) initialized
      // to WasmInvalidStackPageSentinel so zero-trip loops execute ZERO probes.
      // H1-w309: Exclude bases already assigned to LoopStoreBaseLocals so read-only
      // sub-blocks reuse the loop's WriteMru slot (RW covers R) instead of burning
      // a duplicate QuadReadMru slot or missing into ProbeReadSpan.
      uint32_t QuadCount = 0;
      for (uint32_t Bi = 0; AnyLoopLoad && Bi < Blocks.size() && QuadCount < 4; ++Bi) {
        if (!BlockInLoop[Bi] || (Bi < 64u && ((LoopLoadMask >> Bi) & 1ULL) == 0ULL)) {
          continue;
        }
        TmpRegBase.fill(UINT32_MAX);
        auto RecordReadBase = [&](IR::OrderedNodeWrapper Addr) noexcept {
          const uint32_t BaseLocal = ResolveRegBaseIn(TmpRegBase, Addr);
          if (BaseLocal == UINT32_MAX || (HasHoistedStackPage && BaseLocal == StackBaseLocal)) {
            return;
          }
          for (uint32_t I = 0; I < LoopStoreBaseCount; ++I) {
            if (LoopStoreBaseLocals[I] == BaseLocal) {
              return;
            }
          }
          for (uint32_t I = 0; I < QuadCount; ++I) {
            if (QuadReadMruBases[I] == BaseLocal) {
              return;
            }
          }
          if (QuadCount < 4) {
            QuadReadMruBases[QuadCount++] = BaseLocal;
          }
        };
        for (const auto [Node, Op] : BlockFullOps(Bi)) {
          if (Op->Op == IR::IROps::OP_LOADMEM) {
            RecordReadBase(IR.GetOp<IR::IROp_LoadMem>(Node)->Addr);
          } else if (Op->Op == IR::IROps::OP_LOADMEMTSO) {
            RecordReadBase(IR.GetOp<IR::IROp_LoadMemTSO>(Node)->Addr);
          } else if (Op->Op == IR::IROps::OP_WASMLOADMEM) {
            RecordReadBase(IR.GetOp<IR::IROp_WasmLoadMem>(Node)->Addr);
          } else if (Op->Op == IR::IROps::OP_WASMLOADMEMTSO) {
            RecordReadBase(IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node)->Addr);
          } else if (Op->Op == IR::IROps::OP_LOADMEMPAIR) {
            // H2-w376: Track SIMD/pair and non-temporal vector loads for QuadReadMru.
            RecordReadBase(IR.GetOp<IR::IROp_LoadMemPair>(Node)->Addr);
          } else if (Op->Op == IR::IROps::OP_VLOADNONTEMPORAL) {
            RecordReadBase(IR.GetOp<IR::IROp_VLoadNonTemporal>(Node)->Addr);
          } else {
            UpdateRegBaseLocal(TmpRegBase, Node, Op);
          }
        }
      }
      if (QuadCount >= 2 || (QuadCount >= 1 && LoopStoreBaseCount >= 1)) {
        HasQuadReadMru = true;
        // H3-w309: Chain QuadReadMru sentinel init via local.tee (and reuse ConstI64Cache
        // from LocalTee(WasmMruReadPageLocal) -> -10 B / -1 op on QuadReadMru loops).
        Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
        Function.LocalTee(WasmMruRead3PageLocal);
        Function.LocalSet(WasmMruRead4PageLocal);
      }
    }
  }
  const bool HasHoistedDefaultMxcsr = !SystemImports.NativeFloatMath && HasSSEFloatFastPathOp && !WritesMXCSR;
  if (HasHoistedDefaultMxcsr) {
    constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 prologue could not load MXCSR");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Const(0x1F80);
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(0x9FC0);
    Function.I64Eq();
    Function.I32Const(1);
    Function.I32Shl();
    Function.I32Or();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmDefaultMxcsrLocal);
  }
  const bool HasHoistedSysFlags = HasDecodedSyscall && GuestAddressSize == IR::OpSize::i64Bit && !WritesSystemFlags;
  const bool HasHoistedFastSyscall =
    HasInlineableSyscall && HasInternalLoop && GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx;
  const bool HasDeferredSyscallR11 =
    HasHoistedFastSyscall && HasHoistedSysFlags && !HasStringMemOp &&
    !HasUnexpectedMaterializeOp && !CheckTF;
  auto& BlockReadsIncomingR11 = Scratch.BlockReadsIncomingR11;
  if (HasDeferredSyscallR11) {
    BlockReadsIncomingR11.assign(Blocks.size(), 0);
    constexpr uint32_t R11ContextOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);
    auto ContextOverlapsR11 = [&](uint32_t Offset, uint32_t Bytes) noexcept {
      return Offset < R11ContextOffset + sizeof(uint64_t) && R11ContextOffset < Offset + Bytes;
    };
    auto IsR11Reg = [](IR::PhysicalRegister Reg) noexcept {
      return Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg == FEXCore::X86State::REG_R11;
    };
    for (uint32_t BlockIdx = 0; BlockIdx < Blocks.size(); ++BlockIdx) {
      bool BlockWroteR11 = false;
      for (auto [CodeNode, IROp] : BlockFullOps(BlockIdx)) {
        if (!BlockWroteR11) {
          if (IROp->Op == IR::IROps::OP_LOADREGISTER) {
            const auto* Load = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
            if (Load->Class == IR::RegClass::GPR && Load->Reg == FEXCore::X86State::REG_R11) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          }
          if (IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED || IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED ||
              IROp->Op == IR::IROps::OP_CONTEXTCLEAR) {
            BlockReadsIncomingR11[BlockIdx] = true;
          } else if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
            if (ContextOverlapsR11(IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Offset, ContextAccessBytes(IROp->Size))) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
            if (ContextOverlapsR11(IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset, ContextAccessBytes(IROp->Size))) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          } else if (IROp->Op == IR::IROps::OP_LOADCONTEXTPAIR) {
            if (ContextOverlapsR11(IR.GetOp<IR::IROp_LoadContextPair>(CodeNode)->Offset, ContextAccessBytes(IROp->Size) * 2)) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          } else if (IROp->Op == IR::IROps::OP_STORECONTEXTPAIR) {
            if (ContextOverlapsR11(IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset, ContextAccessBytes(IROp->Size) * 2)) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          }
          const uint8_t NumArgs = IR::GetRAArgs(IROp->Op);
          for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
            const auto Arg = IROp->Args[ArgIdx];
            if (Arg.IsInvalid()) continue;
            if (Arg.IsImmediate()) {
              if (IsR11Reg(IR::PhysicalRegister(Arg))) {
                BlockReadsIncomingR11[BlockIdx] = true;
              }
            } else {
              const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
              if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET &&
                  IsR11Reg(IR::PhysicalRegister(IR.GetNode(Arg)))) {
                BlockReadsIncomingR11[BlockIdx] = true;
              }
            }
          }
          if (((IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER) &&
               IsR11Reg(IR::PhysicalRegister(CodeNode))) ||
              IROp->Op == IR::IROps::OP_WASMSYSCALL) {
            BlockWroteR11 = true;
          }
        }
        if (IROp->Op == IR::IROps::OP_JUMP || IROp->Op == IR::IROps::OP_CONDJUMP ||
            IROp->Op == IR::IROps::OP_EXITFUNCTION || IROp->Op == IR::IROps::OP_SYSCALL ||
            IROp->Op == IR::IROps::OP_WASMSYSCALL || IROp->Op == IR::IROps::OP_BREAK ||
            IROp->Op == IR::IROps::OP_CPUID || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
          break;
        }
      }
    }
  }
  if (HasHoistedSysFlags) {
    static_assert(Flags8Offset % 8 == 0);
    Function.LocalGet(WasmStateParameter);
    Require(Function.V128Load(Flags8Offset, 3), "Wasm64 prologue could not load flags[8..23]");
    Function.LocalTee(WasmMemFastVecLocal);
    Function.I32Const(7);
    Function.I8x16Shl();
    Function.I8x16Bitmask();
    Function.I32Const(0x3F53);
    Function.I32And();
    Function.LocalGet(WasmMemFastVecLocal);
    Function.I8x16Bitmask();
    Function.I32Const(0x0004);
    Function.I32And();
    Function.I32Or();
    Function.I32Const(8);
    Function.I32Shl();
    Function.I64ExtendI32U();
    Function.I64Const(2);
    Function.I64Or();
    Function.LocalSet(WasmPackedSysFlagsLocal);
  }
  if (HasHoistedFastSyscall) {
    constexpr uint32_t FastCtxPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(FastCtxPtrOffset), "Wasm64 prologue could not load FastSyscallContext pointer");
    Function.LocalTee(WasmMruReadPageLocal);
    Function.I64Eqz();
    Function.If();
    Function.I64Const(0);
    Function.LocalSet(WasmMruReadDeltaLocal);
    Function.I64Const(0);
    Function.LocalSet(WasmMruWritePageLocal);
    Function.Else();
    Function.LocalGet(WasmMruReadPageLocal);
    Require(Function.I64Load32U(offsetof(WasmFastSyscallContext, FastFlags)),
            "Wasm64 prologue could not load FastFlags");
    Function.LocalSet(WasmMruReadDeltaLocal);
    Function.LocalGet(WasmMruReadPageLocal);
    Require(Function.I64Load(SystemImports.IsArm64Guest ? offsetof(WasmFastSyscallContext, SudEnabledPtr)
                                                        : offsetof(WasmFastSyscallContext, FdModeTable)),
            "Wasm64 prologue could not load hoisted fast-syscall context field");
    Function.LocalSet(WasmMruWritePageLocal);
    Function.End();
    if (HasDeferredSyscallR11) {
      Function.I64Const(0);
      Function.LocalSet(WasmMruWriteDeltaLocal);
    }
  }

  if (PhaseProf) {
    const uint64_t ProfFnProEnd = PhaseProfileNowNs();
    PhaseProf->IrRestoreRestNs += ProfFnProEnd - ProfBudgetEnd;
    PhaseProf->IrFnCtorPrologueNs += ProfFnProEnd - ProfT3;
  }
  const uint64_t ProfFlagsT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  // The initial entry and every backedge select block zero in this case.
  // Keep the block labels for forward jumps but drop the index and switch.
  auto& FlagsLiveIn = Scratch.FlagsLiveIn;
  FlagsLiveIn.clear();
  auto& FlagsLiveInIgnoringReturnExit = Scratch.FlagsLiveInIgnoringReturnExit;
  FlagsLiveInIgnoringReturnExit.clear();
  const bool NeedCrossBlockFlagsLive =
    Blocks.size() > 1 || Blocks[0].SelfLoopBranch != nullptr || InternalExitTarget[0] >= 0;
  if (NeedCrossBlockFlagsLive && !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
      EntryPointTargets.size() <= 96) {
    ComputeFlagsLiveIn(IR, Blocks, BlockIndexByNode, InternalExitTarget, Scratch.AllOps, FlagsLiveIn);
    bool AnyReturnTarget = false;
    for (size_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if (!BlockReturnTargets[Bi].empty() && InternalExitTarget[Bi] < 0) {
        AnyReturnTarget = true;
        break;
      }
    }
    if (AnyReturnTarget) {
      ComputeFlagsLiveIn(IR, Blocks, BlockIndexByNode, InternalExitTarget, Scratch.AllOps, FlagsLiveInIgnoringReturnExit, &BlockReturnTargets);
    }
  }
  if (PhaseProf) {
    PhaseProf->IrFlagsLiveNs += PhaseProfileNowNs() - ProfFlagsT0;
  }
  constexpr uint32_t MaxTableBlocks = 512;
  const bool UseBlockLabels = Blocks.size() > 1 && Blocks.size() <= MaxTableBlocks;
  bool HasInteriorBackedge = HasDecodedSyscall || AnyRawInteriorBackedge;
  if (!HasInteriorBackedge && UseBlockLabels && !CheckTF && !WritesCsIdx) {
    for (uint32_t Bi = 0; Bi < Blocks.size() && !HasInteriorBackedge; ++Bi) {
      if (Blocks[Bi].TermOp == IR::IROps::OP_EXITFUNCTION) {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(Blocks[Bi].TermNode);
        uint64_t DirectConstRIP = 0;
        if (!TryGetRIPConstant(IR, Exit->NewRIP, GuestEntry, DirectConstRIP)) {
          auto CheckTargetList = [&](const auto& Targets, bool FilterGuestEntry) {
            for (const auto& Target : Targets) {
              if (FilterGuestEntry && Target.GuestRIP == GuestEntry && EntryPointTargets.size() > 4) {
                continue;
              }
              if (Target.BlockIndex > 0 && Target.BlockIndex <= Bi) {
                HasInteriorBackedge = true;
                return;
              }
            }
          };
          if (Exit->Hint == IR::BranchHint::Return && !BlockReturnTargets[Bi].empty()) {
            CheckTargetList(BlockReturnTargets[Bi], false);
          } else if (Exit->Hint == IR::BranchHint::Return && EntryPointTargets.size() <= 8) {
            CheckTargetList(EntryPointTargets, true);
          } else if (Exit->Hint != IR::BranchHint::Return && EntryPointTargets.size() <= 4) {
            CheckTargetList(EntryPointTargets, false);
          } else if (Exit->Hint == IR::BranchHint::None && EntryPointTargets.size() <= 64) {
            CheckTargetList(EntryPointTargets, false);
          }
        }
      }
    }
  }
  const bool LoopStartsAtEntry = UseBlockLabels && GuestEntries.size() == 1 && EntryBlockIndex == 0 && !HasInteriorBackedge;
  const bool SingleLoopHeaderMultiEntry =
    UseBlockLabels && !LoopStartsAtEntry && GuestEntries.size() > 1 && NeedsLoopBudgetCheck[0] && !HasInteriorBackedge;
  const bool UseDispatchTable = UseBlockLabels && !LoopStartsAtEntry && !SingleLoopHeaderMultiEntry;
  const bool UseBlock0FastDispatch = UseDispatchTable && (NeedsLoopBudgetCheck[0] || (GuestEntries.size() == 1 && EntryBlockIndex == 0));
  thread_local fextl::vector<uint8_t> DispatchableBlock;
  auto& NonZeroDispatchTargets = Scratch.NonZeroDispatchTargets;
  NonZeroDispatchTargets.clear();
  auto& AllDispatchTargets = Scratch.AllDispatchTargets;
  AllDispatchTargets.clear();
  size_t DeadDispatchEntries = 0;
  if (Blocks.size() == 1 && EntryBlockIndex == 0 && !HasDecodedSyscall) {
    DispatchableBlock.assign(1, true);
    AllDispatchTargets.push_back(0);
  } else {
    DispatchableBlock.assign(RawBackedgeTargets.begin(), RawBackedgeTargets.end());
    DispatchableBlock[EntryBlockIndex] = true;
    for (const auto& Target : EntryPointTargets) {
      DispatchableBlock[Target.BlockIndex] = true;
    }
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      for (const auto& Target : BlockReturnTargets[Bi]) {
        DispatchableBlock[Target.BlockIndex] = true;
      }
    }
    if (HasDecodedSyscall) {
      std::fill(DispatchableBlock.begin(), DispatchableBlock.end(), true);
    }
    for (uint32_t I = 0; I < Blocks.size(); ++I) {
      if (!DispatchableBlock[I]) {
        ++DeadDispatchEntries;
      }
    }
    for (uint32_t Pass = 0; Pass < 2; ++Pass) {
      const bool WantBackedge = (Pass == 0);
      for (uint32_t I = 0; I < Blocks.size(); ++I) {
        if (!DispatchableBlock[I] || RawBackedgeTargets[I] != WantBackedge) {
          continue;
        }
        AllDispatchTargets.push_back(I);
        if (I != 0) {
          NonZeroDispatchTargets.push_back(I);
        }
      }
    }
  }
  const bool UseDirectSmallDispatch = !HasDecodedSyscall;
  const bool PruneLargeDispatchTable =
    !HasDecodedSyscall && (DeadDispatchEntries >= 16 || (SingleLoopHeaderMultiEntry && DeadDispatchEntries > 0));
  if (GuestEntries.size() == 1) {
    // H1-w291: Skip redundant prologue RIP init when the single entry block
    // immediately writes WasmActiveGuestRIPLocal before any read.
    const bool EntryBlockSetsActiveRIP =
      !SystemImports.DirectFlatGuestMemory &&
      EntryBlockIndex < Blocks.size() &&
      (Blocks[EntryBlockIndex].Header->EntryPoint || Blocks[EntryBlockIndex].Header->GuestBlockBoundary);
    if (!EntryBlockSetsActiveRIP) {
      Function.I64Const(std::bit_cast<int64_t>(GuestEntry));
      Function.LocalSet(WasmActiveGuestRIPLocal);
    }
    if (!LoopStartsAtEntry) {
      Function.I64Const(EntryBlockIndex);
      Function.LocalSet(WasmBlockIndexLocal);
    }
  } else {
    std::sort(GuestEntries.begin(), GuestEntries.end());
    Require(std::adjacent_find(GuestEntries.begin(), GuestEntries.end()) == GuestEntries.end(),
            "Wasm64 IR contains duplicate guest entry addresses");

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(offsetof(FEXCore::Core::CpuStateFrame, State.rip), 3), "Wasm64 could not load the saved guest RIP");
    Function.LocalSet(WasmActiveGuestRIPLocal);

    bool EmittedPrologueTable = false;
    if (EntryPointTargets.size() >= 5 && EntryPointTargets.size() <= 64) {
      const size_t K = EntryPointTargets.size();
      size_t MinPow2 = 1;
      while (MinPow2 < K) {
        MinPow2 <<= 1;
      }
      constexpr uint64_t Multipliers[] = {
        1ULL, 3ULL, 5ULL, 7ULL, 11ULL, 13ULL, 17ULL, 31ULL, 65537ULL,
        0x9E3779B97F4A7C15ULL, 0xBF58476D1CE4E5B9ULL, 0x94D049BB133111EBULL,
      };
      constexpr uint32_t Shifts[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 28, 32, 48, 56};
      size_t ChosenTableSize = 0;
      uint64_t ChosenMult = 0;
      uint32_t ChosenShift = 0;
      std::array<int16_t, 128> BucketToTarget {};
      auto FindPerfectHash = [&]() {
        for (size_t TableSize = MinPow2; TableSize <= 128 && TableSize <= MinPow2 * 4; TableSize <<= 1) {
          const uint64_t Mask = static_cast<uint64_t>(TableSize - 1);
          for (uint64_t Mult : Multipliers) {
            for (uint32_t Shift : Shifts) {
              BucketToTarget.fill(-1);
              bool Collision = false;
              for (size_t i = 0; i < K; ++i) {
                const uint32_t Bucket = static_cast<uint32_t>(((EntryPointTargets[i].GuestRIP * Mult) >> Shift) & Mask);
                if (BucketToTarget[Bucket] >= 0) {
                  Collision = true;
                  break;
                }
                BucketToTarget[Bucket] = static_cast<int16_t>(i);
              }
              if (!Collision) {
                ChosenTableSize = TableSize;
                ChosenMult = Mult;
                ChosenShift = Shift;
                return true;
              }
            }
          }
        }
        return false;
      };
      if (FindPerfectHash()) {
        Function.Block(); // $Done
        const uint32_t DoneDepth = Function.CurrentControlDepth();
        Function.Block(); // $Miss
        const uint32_t MissDepth = Function.CurrentControlDepth();
        for (size_t t = 0; t < K; ++t) {
          Function.Block();
        }
        thread_local fextl::vector<uint32_t> PerfectHashTableDepths;
        if (PerfectHashTableDepths.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(PerfectHashTableDepths);
        }
        PerfectHashTableDepths.assign(ChosenTableSize, static_cast<uint32_t>(K));
        auto& TableDepths = PerfectHashTableDepths;
        for (size_t b = 0; b < ChosenTableSize; ++b) {
          if (BucketToTarget[b] >= 0) {
            TableDepths[b] = static_cast<uint32_t>(BucketToTarget[b]);
          }
        }
        Function.LocalGet(WasmActiveGuestRIPLocal);
        if (ChosenMult != 1) {
          Function.I64Const(std::bit_cast<int64_t>(ChosenMult));
          Function.I64Mul();
        }
        if (ChosenShift != 0) {
          Function.I64Const(static_cast<int64_t>(ChosenShift));
          Function.I64ShrU();
        }
        Function.I32WrapI64();
        Function.I32Const(static_cast<int32_t>(ChosenTableSize - 1));
        Function.I32And();
        Require(Function.BrTable(std::span<const uint32_t> {TableDepths}, static_cast<uint32_t>(K)),
                "Wasm64 could not encode prologue entrypoint br_table");
        for (size_t t = 0; t < K; ++t) {
          Function.End();
          Function.LocalGet(WasmActiveGuestRIPLocal);
          Function.I64Const(std::bit_cast<int64_t>(EntryPointTargets[t].GuestRIP));
          Function.I64Ne();
          const uint32_t CurDepth = Function.CurrentControlDepth();
          Require(CurDepth >= MissDepth, "Wasm64 prologue table dispatch depth underflow");
          Require(Function.BrIf(CurDepth - MissDepth), "Wasm64 could not branch to prologue table miss");
          Function.I64Const(EntryPointTargets[t].BlockIndex);
          Function.LocalSet(WasmBlockIndexLocal);
          Require(Function.Br(CurDepth - DoneDepth), "Wasm64 could not branch to prologue table done");
        }
        Function.End(); // $Miss
        Function.Unreachable();
        Function.End(); // $Done
        EmittedPrologueTable = true;
      }
    }

    if (!EmittedPrologueTable) {
      Function.Block();
      for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
        const auto* Header = Blocks[BlockIndex].Header;
        if (!Header->EntryPoint) {
          continue;
        }
        Function.LocalGet(WasmActiveGuestRIPLocal);
        Function.I64Const(std::bit_cast<int64_t>(GuestEntry + Header->GuestEntryOffset));
        Function.I64Eq();
        Function.If();
        Function.I64Const(BlockIndex);
        Function.LocalSet(WasmBlockIndexLocal);
        Require(Function.Br(1), "Wasm64 could not select guest entry block {}", BlockIndex);
        Function.End();
      }
      // Do not dispatch internal IR blocks, or default to the original entry
      // when a stale caller supplies an address outside this compilation.
      Function.Unreachable();
      Function.End();
    }
  }
  // Multi-exit functions share one materialize + budget-check + tail-resolve
  // epilogue; each Op_ExitFunction stores NewRIP and branches here.
  uint32_t SharedTailExitDepth = 0;
  if (ExternalExitFunctionCount >= 2) {
    Function.Block();
    SharedTailExitDepth = Function.CurrentControlDepth();
  }
  // Invalidation exits carry EntryToInvalidate (i64) to a single shared cold
  // materialize + RIP publish + invalidate helper + Continue return epilogue.
  uint32_t SharedInvalidateExitDepth = 0;
  if (SystemImports.InvalidateCode.has_value()) {
    Function.Block(CodeEmitter::ValType::I64);
    SharedInvalidateExitDepth = Function.CurrentControlDepth();
  }
  // Cold exits carry only their reason to the common spill and RIP publish.
  // Every guest register remains in its local until that block is reached.
  Function.Block(CodeEmitter::ValType::I64);
  const auto SharedColdExitDepth = Function.CurrentControlDepth();
  uint32_t SharedSmcColdExitDepth = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  const bool EnableSharedSmcExit = memory_snapshot() && !isolated_rmw() && HasPotentialGuestMem && !CheckTF;
  if (EnableSharedSmcExit) {
    Function.Block(CodeEmitter::ValType::I64);
    SharedSmcColdExitDepth = Function.CurrentControlDepth();
  }
#endif
  Function.Loop();
  const auto DispatchLoopDepth = Function.CurrentControlDepth();

  if (LoopStartsAtEntry) {
    for (size_t I = 1; I < Blocks.size(); ++I) {
      Function.Block();
    }
  } else if (SingleLoopHeaderMultiEntry) {
    Function.Block(); // $Trap
    for (size_t I = 1; I < Blocks.size(); ++I) {
      Function.Block();
    }
    Function.LocalGet(WasmBlockIndexLocal);
    Function.I32WrapI64();
    Function.If();
      if (UseDirectSmallDispatch && NonZeroDispatchTargets.size() <= 2) {
        Function.LocalGet(WasmBlockIndexLocal);
        Function.LocalSet(WasmScratchLocal0);
        Function.I64Const(0);
        Function.LocalSet(WasmBlockIndexLocal);
        for (uint32_t T : NonZeroDispatchTargets) {
          Function.LocalGet(WasmScratchLocal0);
          Function.I64Const(static_cast<int64_t>(T));
          Function.I64Eq();
          Require(Function.BrIf(T), "Wasm64 direct single-header multi-entry dispatch");
        }
        Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 single-header dispatch trap");
      } else {
        thread_local fextl::vector<uint32_t> Depths;
        if (Depths.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(Depths);
        }
        Depths.clear();
        Depths.reserve(Blocks.size() - 1);
        for (size_t I = 1; I < Blocks.size(); ++I) {
          Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[I])
                             ? static_cast<uint32_t>(I)
                             : static_cast<uint32_t>(Blocks.size()));
        }
        Function.LocalGet(WasmBlockIndexLocal);
        Function.I32WrapI64();
        Function.I64Const(0);
        Function.LocalSet(WasmBlockIndexLocal);
        Function.I32Const(1);
        Function.I32Sub();
        Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                "Wasm64 could not encode the single-header multi-entry dispatch table");
      }
    Function.End();
  } else if (UseDispatchTable) {
    if (UseBlock0FastDispatch) {
      Function.Block(); // $Trap
      for (size_t I = 1; I < Blocks.size(); ++I) {
        Function.Block();
      }
      Function.LocalGet(WasmBlockIndexLocal);
      Function.I32WrapI64();
      Function.IfUnlikely();
        if (UseDirectSmallDispatch && NonZeroDispatchTargets.size() <= 2) {
          for (uint32_t T : NonZeroDispatchTargets) {
            Function.LocalGet(WasmBlockIndexLocal);
            Function.I64Const(static_cast<int64_t>(T));
            Function.I64Eq();
            Require(Function.BrIf(T), "Wasm64 direct block-0 fast dispatch");
          }
          Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 block-0 fast dispatch trap");
        } else {
          thread_local fextl::vector<uint32_t> Depths;
          if (Depths.capacity() > CompileScratch::kVecCapLimit) {
            fextl::vector<uint32_t>().swap(Depths);
          }
          Depths.clear();
          Depths.reserve(Blocks.size() - 1);
          for (size_t I = 1; I < Blocks.size(); ++I) {
            Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[I])
                               ? static_cast<uint32_t>(I)
                               : static_cast<uint32_t>(Blocks.size()));
          }
          Function.LocalGet(WasmBlockIndexLocal);
          Function.I32WrapI64();
          Function.I32Const(1);
          Function.I32Sub();
          Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                  "Wasm64 could not encode the block-0 fast dispatch table");
        }
      Function.End();
    } else {
      // Each table target exits to the corresponding IR body. Only the
      // default reaches the trap.
      Function.Block();
      for (uint32_t Depth = 0; Depth < Blocks.size(); ++Depth) {
        Function.Block();
      }
      if (UseDirectSmallDispatch && AllDispatchTargets.size() <= 2) {
        for (uint32_t T : AllDispatchTargets) {
          Function.LocalGet(WasmBlockIndexLocal);
          Function.I64Const(static_cast<int64_t>(T));
          Function.I64Eq();
          Require(Function.BrIf(T), "Wasm64 direct IR dispatch");
        }
        Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 IR dispatch trap");
      } else {
        thread_local fextl::vector<uint32_t> Depths;
        if (Depths.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(Depths);
        }
        Depths.clear();
        Depths.reserve(Blocks.size());
        for (uint32_t Depth = 0; Depth < Blocks.size(); ++Depth) {
          Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[Depth])
                             ? Depth
                             : static_cast<uint32_t>(Blocks.size()));
        }
        Function.LocalGet(WasmBlockIndexLocal);
        Function.I32WrapI64();
        Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                "Wasm64 could not encode the IR dispatch table");
      }
    }
  }

  struct DirectJumpTableInfo {
    size_t TriggerIdx = 0;
    IR::OrderedNodeWrapper IndexWrapper {};
    fextl::vector<uint32_t> TargetBlocks;
    uint64_t TableAddr = 0;
    bool ProvenInBounds = false;
    uint8_t MissReplayMask = 0;
    fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> MissReplayNodes;
  };
  thread_local fextl::vector<std::optional<DirectJumpTableInfo>> BlockDirectJumpTables;
  if (BlockDirectJumpTables.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<DirectJumpTableInfo>>().swap(BlockDirectJumpTables);
  }
  BlockDirectJumpTables.clear();
  if (ReadOnlyMemory.Read != nullptr && !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
      UseBlockLabels && EntryPointTargets.size() >= 2 && EntryPointTargets.size() <= 64) {
    // Z2 W568: Lazy-allocate BlockDirectJumpTables only when a jump table is found.
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if ((UseDispatchTable && Blocks[Bi].SelfLoopBranch != nullptr) ||
          Blocks[Bi].TermOp != IR::IROps::OP_EXITFUNCTION || Blocks[Bi].OpTermLen < 2) {
        continue;
      }
      const auto JTOps = BlockTermOps(Bi);
      auto ExtractReg = [&](IR::OrderedNodeWrapper W) noexcept -> std::optional<IR::PhysicalRegister> {
        if (W.IsInvalid()) {
          return std::nullopt;
        }
        if (!W.IsImmediate()) {
          const auto OpKind = IR.GetOp<IR::IROp_Header>(W)->Op;
          if (OpKind == IR::IROps::OP_INLINECONSTANT || OpKind == IR::IROps::OP_INLINEENTRYPOINTOFFSET ||
              OpKind == IR::IROps::OP_CONSTANT) {
            return std::nullopt;
          }
        }
        return W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
      };
      const size_t IdxExit = JTOps.size() - 1;
      const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(JTOps[IdxExit].first);
      const auto TReg = Exit->Hint == IR::BranchHint::None ? ExtractReg(Exit->NewRIP) : std::nullopt;
      if (!TReg || TReg->AsRegClass() != IR::RegClass::GPR) {
        continue;
      }
      const size_t IdxLoad = IdxExit - 1;
      const auto [LoadNode, LoadHeader] = JTOps[IdxLoad];
      const bool IsSupportedLoad =
        LoadHeader->Op == IR::IROps::OP_LOADMEM || LoadHeader->Op == IR::IROps::OP_LOADMEMTSO ||
        LoadHeader->Op == IR::IROps::OP_WASMLOADMEM || LoadHeader->Op == IR::IROps::OP_WASMLOADMEMTSO;
      if (!IsSupportedLoad || LoadHeader->Size != IR::OpSize::i64Bit || IR::PhysicalRegister(LoadNode) != *TReg) {
        continue;
      }
      IR::RegClass LoadClass = IR::RegClass::GPR;
      IR::OrderedNodeWrapper LoadAddr {};
      IR::OrderedNodeWrapper LoadOffset {};
      IR::MemOffsetType LoadOffsetType = IR::MemOffsetType::SXTX;
      uint8_t LoadOffsetScale = 1;
      if (LoadHeader->Op == IR::IROps::OP_LOADMEMTSO) {
        const auto* LM = IR.GetOp<IR::IROp_LoadMemTSO>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else if (LoadHeader->Op == IR::IROps::OP_LOADMEM) {
        const auto* LM = IR.GetOp<IR::IROp_LoadMem>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else if (LoadHeader->Op == IR::IROps::OP_WASMLOADMEMTSO) {
        const auto* LM = IR.GetOp<IR::IROp_WasmLoadMemTSO>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else {
        const auto* LM = IR.GetOp<IR::IROp_WasmLoadMem>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      }
      if (LoadClass != IR::RegClass::GPR) {
        continue;
      }
      auto IsValidIndexWrapper = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
        const auto R = ExtractReg(W);
        return R && (R->AsRegClass() == IR::RegClass::GPR || R->AsRegClass() == IR::RegClass::GPRFixed);
      };
      PreScanConstTracker JTConsts {IR, GuestEntry};
      JTConsts.Reset();
      bool Matched = false;
      uint64_t TableAddr = 0;
      size_t TriggerIdx = 0;
      IR::OrderedNodeWrapper IndexWrapper {};
      const auto AReg = LoadOffset.IsInvalid() ? ExtractReg(LoadAddr) : std::nullopt;
      if (LoadOffset.IsInvalid() && IdxLoad >= 1 && AReg && AReg->AsRegClass() == IR::RegClass::GPR) {
        const size_t IdxAdd = IdxLoad - 1;
        const auto [AddNode, AddHeader] = JTOps[IdxAdd];
        if (AddHeader->Op == IR::IROps::OP_ADDSHIFT &&
            AddHeader->Size == IR::OpSize::i64Bit &&
            IR::PhysicalRegister(AddNode) == *AReg) {
          const auto* AddShift = IR.GetOp<IR::IROp_AddShift>(AddNode);
          if (AddShift->Shift == IR::ShiftType::LSL && AddShift->ShiftAmount == 3 &&
              IsValidIndexWrapper(AddShift->Src2)) {
            for (size_t k = 0; k < IdxAdd; ++k) {
              JTConsts.Observe(JTOps[k].first, JTOps[k].second);
            }
            if (JTConsts.Resolve(AddShift->Src1, TableAddr)) {
              IndexWrapper = AddShift->Src2;
              TriggerIdx = IdxAdd;
              const auto Src1Reg = ExtractReg(AddShift->Src1);
              const auto IdxReg = ExtractReg(IndexWrapper);
              if (IdxAdd >= 1 && JTOps[IdxAdd - 1].second->Op == IR::IROps::OP_CONSTANT &&
                  Src1Reg && IdxReg && Src1Reg->AsRegClass() == IR::RegClass::GPR &&
                  IR::PhysicalRegister(JTOps[IdxAdd - 1].first) == *Src1Reg &&
                  !(*Src1Reg == *IdxReg)) {
                TriggerIdx = IdxAdd - 1;
              }
              Matched = true;
            }
          }
        }
      } else if (!LoadOffset.IsInvalid() && LoadOffsetScale == 8 &&
                 LoadOffsetType == IR::MemOffsetType::SXTX &&
                 IsValidIndexWrapper(LoadOffset)) {
        for (size_t k = 0; k < IdxLoad; ++k) {
          JTConsts.Observe(JTOps[k].first, JTOps[k].second);
        }
        if (JTConsts.Resolve(LoadAddr, TableAddr)) {
          IndexWrapper = LoadOffset;
          TriggerIdx = IdxLoad;
          Matched = true;
        }
      }
      if (Matched && TableAddr >= WasmMemoryPageSize) {
        constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
        constexpr uint64_t MaxJumpDist = WasmMemoryPageSize * 8;
        thread_local fextl::vector<uint32_t> TargetBlocks;
        if (TargetBlocks.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(TargetBlocks);
        }
        TargetBlocks.clear();
        size_t FoundCount = 0;
        size_t LastFoundLen = 0;
        for (uint64_t i = 0; i < 64; ++i) {
          uint64_t CandidateRIP = 0;
          if (!ReadOnlyMemory.Read(ReadOnlyMemory.UserData, TableAddr + i * sizeof(uint64_t),
                                   &CandidateRIP, sizeof(CandidateRIP))) {
            break;
          }
          std::optional<uint32_t> FoundBlock;
          for (const auto& Target : EntryPointTargets) {
            if (Target.GuestRIP == CandidateRIP) {
              FoundBlock = Target.BlockIndex;
              break;
            }
          }
          if (FoundBlock.has_value()) {
            TargetBlocks.push_back(*FoundBlock);
            ++FoundCount;
            LastFoundLen = TargetBlocks.size();
          } else if ((CandidateRIP < Entry && Entry - CandidateRIP < MaxJumpDist) ||
                     (CandidateRIP >= Entry && CandidateRIP - Entry < MaxJumpDist)) {
            TargetBlocks.push_back(kJumpTableMissBlock);
          } else {
            break;
          }
        }
        TargetBlocks.resize(LastFoundLen);
        if (FoundCount >= 2) {
          if (BlockDirectJumpTables.empty()) {
            BlockDirectJumpTables.resize(Blocks.size());
          }
          BlockDirectJumpTables[Bi] = DirectJumpTableInfo {
            .TriggerIdx = TriggerIdx,
            .IndexWrapper = IndexWrapper,
            .TargetBlocks = std::move(TargetBlocks),
            .TableAddr = TableAddr,
          };
        }
      }
    }
  }

  auto& BlockPredCount = Scratch.BlockPredCount;
  BlockPredCount.assign(Blocks.size(), 0);
  if (EntryBlockIndex < BlockPredCount.size()) {
    BlockPredCount[EntryBlockIndex] += 2;
  }
  for (const auto& Target : EntryPointTargets) {
    if (Target.BlockIndex < BlockPredCount.size()) {
      BlockPredCount[Target.BlockIndex] += 2;
    }
  }
  for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
    const auto& B = Blocks[Bi];
    switch (B.TermOp) {
    case IR::IROps::OP_JUMP: {
      const auto* Jump = IR.GetOp<IR::IROp_Jump>(B.TermNode);
      if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      break;
    }
    case IR::IROps::OP_CONDJUMP: {
      const auto* Jump = IR.GetOp<IR::IROp_CondJump>(B.TermNode);
      if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      break;
    }
    case IR::IROps::OP_EXITFUNCTION: {
      if (InternalExitTarget[Bi] >= 0) {
        ++BlockPredCount[InternalExitTarget[Bi]];
      } else if (Bi < BlockDirectJumpTables.size() && BlockDirectJumpTables[Bi].has_value()) {
        for (const uint32_t T : BlockDirectJumpTables[Bi]->TargetBlocks) {
          if (T != std::numeric_limits<uint32_t>::max() && T < BlockPredCount.size()) {
            ++BlockPredCount[T];
          }
        }
      }
      break;
    }
    default:
      break;
    }
  }

#if defined(WAFEX_SNAPSHOT_COMPILER)
  const bool SnapshotLoopMemory = memory_snapshot();
#else
  constexpr bool SnapshotLoopMemory = false;
#endif
  const uint64_t ProfDefT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  thread_local fextl::vector<std::optional<DeferredSelfLoopTail>> BlockDeferredSelfLoopTails;
  if (BlockDeferredSelfLoopTails.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<DeferredSelfLoopTail>>().swap(BlockDeferredSelfLoopTails);
  }
  BlockDeferredSelfLoopTails.clear();
  if (HasExplicitLoopBackEdge && !CheckTF && GuestAddressSize == IR::OpSize::i64Bit && EntryPointTargets.size() <= 64) {
    for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
      const auto& Block = Blocks[BlockIndex];
      if (Block.SelfLoopBranch &&
          (UseDispatchTable || ((LoopStartsAtEntry || SingleLoopHeaderMultiEntry) && BlockIndex == 0)) &&
          NeedsLoopBudgetCheck[BlockIndex]) {
        const bool AllowMruSingleLoadSubAssign =
          UseBlockLabels && HasMruPageCache && HasHoistedPageCache &&
          !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
          !HasDeferredSyscallR11 && !SystemImports.DirectFlatGuestMemory &&
          FastMem.HoistTracker == nullptr && !HasDecodedSyscall &&
          EntryPointTargets.size() <= 64;
        auto Matched = MatchDeferredSelfLoopTail(
          IR, Block.Node, Block.SelfLoopBranch, SnapshotLoopMemory, AllowMruSingleLoadSubAssign);
        if (Matched.has_value()) {
          if (BlockDeferredSelfLoopTails.empty()) {
            BlockDeferredSelfLoopTails.resize(Blocks.size());
          }
          BlockDeferredSelfLoopTails[BlockIndex] = std::move(Matched);
        }
      }
    }
  }
  thread_local fextl::vector<std::optional<DeferredCondJumpTail>> BlockDeferredCondTails;
  if (BlockDeferredCondTails.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<DeferredCondJumpTail>>().swap(BlockDeferredCondTails);
  }
  BlockDeferredCondTails.clear();
  struct ColdEdgeFlagReplayPlan {
    uint8_t MissingMask = 0;
    fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> ReplayNodes;
    bool UseSubAssignInverse = false;
    uint32_t InvDstLocal = 0;
    uint64_t InvConst = 0;
    uint32_t InvWidth = 64;
    uint32_t InvCarryInvert = 0;
  };
  thread_local fextl::vector<std::optional<ColdEdgeFlagReplayPlan>> BlockColdEdgeFlagReplays;
  if (BlockColdEdgeFlagReplays.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<ColdEdgeFlagReplayPlan>>().swap(BlockColdEdgeFlagReplays);
  }
  BlockColdEdgeFlagReplays.clear();
  uint8_t RegionDeferredExtRetFlagKinds = 0;
  struct SharedSubAssignReplayInfo {
    bool Active = false;
    IR::PhysicalRegister DstReg {IR::RegClass::Invalid, 0};
    uint64_t Const = 0;
    uint32_t CarryInvert = 0;
    bool HasPF = false;
    bool HasAF = false;
    bool PreserveCF = false;
    uint32_t Width = 64;
  };
  SharedSubAssignReplayInfo SharedSubAssignReplay;
  if (!FlagsLiveIn.empty() && EntryPointTargets.size() <= 96) {
    // Z2 W568: Lazy-allocate BlockDeferredCondTails and BlockColdEdgeFlagReplays on first write.
    for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
      const auto& Block = Blocks[BlockIndex];
      const auto* SelfLoopBranch = (UseDispatchTable || SnapshotLoopMemory) ? Block.SelfLoopBranch : nullptr;
      if ((BlockIndex < BlockDeferredSelfLoopTails.size() && BlockDeferredSelfLoopTails[BlockIndex].has_value()) ||
          SelfLoopBranch || Block.TermOp != IR::IROps::OP_CONDJUMP) {
        continue;
      }
      const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Block.TermNode);
      if (!Jump->FromNZCV || Jump->TrueBlock == Jump->FalseBlock) {
        continue;
      }
      const int32_t TIdx = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
      const int32_t FIdx = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
      if (TIdx < 0 || FIdx < 0) {
        continue;
      }
      uint8_t TLive = FlagsLiveIn[TIdx];
      uint8_t FLive = FlagsLiveIn[FIdx];
      const bool HasSwitchCand = (static_cast<size_t>(TIdx) < BlockDirectJumpTables.size() && BlockDirectJumpTables[TIdx].has_value()) ||
                                 (static_cast<size_t>(FIdx) < BlockDirectJumpTables.size() && BlockDirectJumpTables[FIdx].has_value());
      const bool CanIgnoreRet = !FlagsLiveInIgnoringReturnExit.empty();
      const bool MaybeExtRetDefer =
        CanIgnoreRet &&
        (((TLive & FlagBit_NZCV) != 0 && (FlagsLiveInIgnoringReturnExit[TIdx] & FlagBit_NZCV) == 0) ||
         ((FLive & FlagBit_NZCV) != 0 && (FlagsLiveInIgnoringReturnExit[FIdx] & FlagBit_NZCV) == 0));
      const bool MaybeColdAlignInverse =
#if defined(WAFEX_SNAPSHOT_COMPILER)
        memory_snapshot() && !HasInlineableSyscall;
#else
        false;
#endif
      if ((TLive & FlagBit_NZCV) != 0 && (FLive & FlagBit_NZCV) != 0 &&
          !HasSwitchCand && !MaybeExtRetDefer && !MaybeColdAlignInverse) {
        continue;
      }
      if (auto Cand = MatchDeferredCondJumpTailOps(IR, BlockTermOps(BlockIndex))) {
        uint8_t CandWriteMask = FlagBit_NZCV;
        for (const auto& [RNode, RHeader] : Cand->ReplayNodes) {
          (void)RNode;
          if (RHeader->Op == IR::IROps::OP_STOREPF || RHeader->Op == IR::IROps::OP_SUB) {
            CandWriteMask |= FlagBit_PF;
          } else if (RHeader->Op == IR::IROps::OP_STOREAF) {
            CandWriteMask |= FlagBit_AF;
          }
        }
        TLive = static_cast<uint8_t>(TLive & CandWriteMask);
        FLive = static_cast<uint8_t>(FLive & CandWriteMask);
        auto RefineGuardedJumpTableLive = [&](uint32_t SuccBi, bool IsTrueEdge, uint8_t CurLive) -> uint8_t {
          if (Cand->Kind != DeferredCondJumpTail::CompareKind::Sub) {
            return CurLive;
          }
          if (SuccBi >= BlockDirectJumpTables.size() || !BlockDirectJumpTables[SuccBi].has_value()) {
            return CurLive;
          }
          const auto& JT = *BlockDirectJumpTables[SuccBi];
          constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
          bool HasMissEntry = false;
          uint8_t InternalLive = 0;
          for (const uint32_t T : JT.TargetBlocks) {
            if (T == kJumpTableMissBlock) {
              HasMissEntry = true;
            } else if (T >= FlagsLiveIn.size()) {
              InternalLive = FlagBit_All;
            } else {
              InternalLive = static_cast<uint8_t>(InternalLive | (FlagsLiveIn[T] & CandWriteMask));
            }
          }
          const auto Cmp1Reg = PhysicalRegForValue(IR, Cand->Cmp1);
          const auto JTIdxReg = PhysicalRegForValue(IR, JT.IndexWrapper);
          uint64_t Cmp2Const = 0;
          if (Cand->CompareSize != IR::OpSize::i64Bit || !Cmp1Reg.has_value() || !JTIdxReg.has_value() ||
              !TryGetIntegerConstant(IR, Cand->Cmp2, Cmp2Const)) {
            return CurLive;
          }
          const auto CurBlockOps = BlockTermOps(BlockIndex);
          auto OverwritesReg = [&](IR::Ref N, const IR::IROp_Header* H, IR::PhysicalRegister R) -> bool {
            if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
              return false;
            }
            if (!(IR::PhysicalRegister(N) == R)) {
              return false;
            }
            if (H->Op == IR::IROps::OP_LOADREGISTER) {
              const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
              if (LR->Class == IR::RegClass::GPR && R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg == LR->Reg) {
                return false;
              }
            }
            return true;
          };
          if (*Cmp1Reg == *JTIdxReg) {
            for (size_t OpIdx = Cand->TriggerIdx + 1; OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
              if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *JTIdxReg)) {
                return CurLive;
              }
            }
          } else {
            ssize_t LastWriteIdx = -1;
            for (size_t OpIdx = 0; OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
              if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *JTIdxReg)) {
                LastWriteIdx = static_cast<ssize_t>(OpIdx);
              }
            }
            if (LastWriteIdx < 0) {
              return CurLive;
            }
            const auto [LastNode, LastHeader] = CurBlockOps[static_cast<size_t>(LastWriteIdx)];
            IR::OrderedNodeWrapper SrcWrapper {};
            if (LastHeader->Op == IR::IROps::OP_STOREREGISTER) {
              SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(LastNode)->Value;
            } else if (LastHeader->Op == IR::IROps::OP_COPY) {
              SrcWrapper = IR.GetOp<IR::IROp_Copy>(LastNode)->Source;
            } else {
              return CurLive;
            }
            const bool SizeCompatible =
              LastHeader->Size == IR::OpSize::i64Bit ||
              (LastHeader->Size == IR::OpSize::i32Bit && !Cand->Cmp1.IsImmediate() &&
               IR.GetOp<IR::IROp_Header>(Cand->Cmp1)->Size == IR::OpSize::i32Bit);
            if (!SizeCompatible) {
              return CurLive;
            }
            const bool DirectNodeMatch =
              !Cand->Cmp1.IsImmediate() && !SrcWrapper.IsImmediate() && SrcWrapper.ID() == Cand->Cmp1.ID();
            if (!DirectNodeMatch) {
              const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
              if (!SrcReg.has_value() || !(*SrcReg == *Cmp1Reg)) {
                return CurLive;
              }
              const size_t Lo = std::min(static_cast<size_t>(LastWriteIdx), Cand->TriggerIdx);
              const size_t Hi = std::max(static_cast<size_t>(LastWriteIdx), Cand->TriggerIdx);
              for (size_t OpIdx = Lo + 1; OpIdx < Hi && OpIdx < CurBlockOps.size(); ++OpIdx) {
                if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *Cmp1Reg)) {
                  return CurLive;
                }
              }
            }
          }
          size_t SuccOpIdx = 0;
          bool NoSuccFlagRead = true;
          for (const auto [SNode, SHeader] : BlockFullOps(SuccBi)) {
            if (SHeader->Op == IR::IROps::OP_EXITFUNCTION) {
              break;
            }
            if (SuccOpIdx < JT.TriggerIdx && OverwritesReg(SNode, SHeader, *JTIdxReg)) {
              return CurLive;
            }
            switch (SHeader->Op) {
            case IR::IROps::OP_LOADNZCV:
            case IR::IROps::OP_LOADPF:
            case IR::IROps::OP_LOADAF:
            case IR::IROps::OP_SELECT:
            case IR::IROps::OP_NZCVSELECT:
            case IR::IROps::OP_NZCVSELECTINCREMENT:
            case IR::IROps::OP_NZCVSELECTV:
            case IR::IROps::OP_CONDSUBNZCV:
            case IR::IROps::OP_CONDADDNZCV:
            case IR::IROps::OP_CARRYINVERT:
            case IR::IROps::OP_RMIFNZCV:
            case IR::IROps::OP_SETSMALLNZV:
            case IR::IROps::OP_SHIFTFLAGS:
            case IR::IROps::OP_ROTATEFLAGS:
            case IR::IROps::OP_ADC:
            case IR::IROps::OP_ADCNZCV:
            case IR::IROps::OP_ADCWITHFLAGS:
            case IR::IROps::OP_ADCZERO:
            case IR::IROps::OP_ADCZEROWITHFLAGS:
            case IR::IROps::OP_SBB:
            case IR::IROps::OP_SBBNZCV:
            case IR::IROps::OP_SBBWITHFLAGS:
            case IR::IROps::OP_NEG:
            case IR::IROps::OP_PARITY:
            case IR::IROps::OP_AXFLAG:
            case IR::IROps::OP_LOADCONTEXT:
            case IR::IROps::OP_LOADCONTEXTPAIR:
            case IR::IROps::OP_LOADCONTEXTINDEXED:
            case IR::IROps::OP_STORECONTEXTINDEXED:
            case IR::IROps::OP_CONTEXTCLEAR:
            case IR::IROps::OP_SYSCALL:
            case IR::IROps::OP_WASMSYSCALL:
            case IR::IROps::OP_THUNK:
            case IR::IROps::OP_BREAK:
            case IR::IROps::OP_CPUID:
            case IR::IROps::OP_CALLBACKRETURN:
            case IR::IROps::OP_DIV:
            case IR::IROps::OP_UDIV:
            case IR::IROps::OP_ATOMICSWAP:
            case IR::IROps::OP_ATOMICFETCHADD:
            case IR::IROps::OP_ATOMICFETCHSUB:
            case IR::IROps::OP_ATOMICFETCHAND:
            case IR::IROps::OP_ATOMICFETCHCLR:
            case IR::IROps::OP_ATOMICFETCHOR:
            case IR::IROps::OP_ATOMICFETCHXOR:
            case IR::IROps::OP_ATOMICFETCHNEG:
            case IR::IROps::OP_CONDJUMP:
            case IR::IROps::OP_JUMP:
              NoSuccFlagRead = false;
              break;
            default:
              break;
            }
            ++SuccOpIdx;
          }
          const uint64_t N = JT.TargetBlocks.size();
          const bool InBounds =
            (!IsTrueEdge && Cand->EffectiveCond == IR::CondClass::UGT && Cmp2Const < N) ||
            (!IsTrueEdge && Cand->EffectiveCond == IR::CondClass::UGE && Cmp2Const <= N) ||
            (IsTrueEdge && Cand->EffectiveCond == IR::CondClass::ULE && Cmp2Const < N) ||
            (IsTrueEdge && Cand->EffectiveCond == IR::CondClass::ULT && Cmp2Const <= N);
          if (!InBounds) {
            return CurLive;
          }
          const bool SingleForwardPred =
            SuccBi > BlockIndex && BlockPredCount[SuccBi] == 1 && JT.TargetBlocks.size() >= 2;
          if (SingleForwardPred) {
            BlockDirectJumpTables[SuccBi]->ProvenInBounds = true;
          }
          if (!NoSuccFlagRead) {
            return CurLive;
          }
          if (!HasMissEntry) {
            return InternalLive;
          }
          if (SingleForwardPred && !Cand->EmitCompareNoFlagsOnDeadNZCV && *Cmp1Reg == *JTIdxReg &&
              JTIdxReg->AsRegClass() == IR::RegClass::GPRFixed &&
              JTIdxReg->Reg != GuestPFRegister && JTIdxReg->Reg != GuestAFRegister) {
            const uint8_t HotLive = static_cast<uint8_t>(InternalLive | (CandWriteMask & FlagBit_AF));
            const uint8_t MissMask = static_cast<uint8_t>(CandWriteMask & ~HotLive);
            if ((HotLive & FlagBit_NZCV) == 0 && MissMask != 0) {
              BlockDirectJumpTables[SuccBi]->MissReplayMask = MissMask;
              BlockDirectJumpTables[SuccBi]->MissReplayNodes = Cand->ReplayNodes;
              return HotLive;
            }
          }
          return CurLive;
        };
        TLive = RefineGuardedJumpTableLive(static_cast<uint32_t>(TIdx), true, TLive);
        FLive = RefineGuardedJumpTableLive(static_cast<uint32_t>(FIdx), false, FLive);

        uint8_t DeferKind = 0;
        if (!FlagsLiveInIgnoringReturnExit.empty() && !HasInlineableSyscall &&
            Cand->Kind == DeferredCondJumpTail::CompareKind::Sub &&
            (Cand->CompareSize == IR::OpSize::i8Bit || Cand->CompareSize == IR::OpSize::i16Bit ||
             Cand->CompareSize == IR::OpSize::i32Bit || Cand->CompareSize == IR::OpSize::i64Bit) &&
            Cand->ReplayNodes.size() == 1 && Cand->ReplayNodes[0].second->Op == IR::IROps::OP_SUBNZCV) {
          switch (Cand->CompareSize) {
          case IR::OpSize::i32Bit: DeferKind = 1u; break;
          case IR::OpSize::i64Bit: DeferKind = 2u; break;
          case IR::OpSize::i8Bit:  DeferKind = 3u; break;
          case IR::OpSize::i16Bit: DeferKind = 4u; break;
          default: break;
          }
        }
        uint8_t TDefer = 0;
        uint8_t FDefer = 0;
        if (DeferKind != 0) {
          if ((TLive & FlagBit_NZCV) != 0 && (TLive & (FlagBit_PF | FlagBit_AF)) == 0 &&
              (FlagsLiveInIgnoringReturnExit[TIdx] & FlagBit_NZCV) == 0) {
            TDefer = DeferKind;
            TLive = static_cast<uint8_t>(TLive & ~FlagBit_NZCV);
          }
          if ((FLive & FlagBit_NZCV) != 0 && (FLive & (FlagBit_PF | FlagBit_AF)) == 0 &&
              (FlagsLiveInIgnoringReturnExit[FIdx] & FlagBit_NZCV) == 0) {
            FDefer = DeferKind;
            FLive = static_cast<uint8_t>(FLive & ~FlagBit_NZCV);
          }
        }
        bool BothNZCVDead = !HasInlineableSyscall && EntryPointTargets.size() <= 96 &&
                            (TLive & FlagBit_NZCV) == 0 && (FLive & FlagBit_NZCV) == 0;
        bool OneSidedNZCV = ((TLive & FlagBit_NZCV) == 0) != ((FLive & FlagBit_NZCV) == 0);
        if (BothNZCVDead || OneSidedNZCV) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
          if (memory_snapshot()) {
            // C1-w152: Keep DeferredCondJumpTail hot-path elision (0 hot-path ops)
            // when a successor block faults on a memory op before redefining flags,
            // by attaching a cold-only flag replay from Cand->ReplayNodes on single-pred
            // edges (falling back to eager edge replay only when unsafe).
            auto IsReplayOpPureSafe = [&](const IR::Ref RNode, const IR::IROp_Header* ROp) -> bool {
              switch (ROp->Op) {
              case IR::IROps::OP_SUBNZCV:
              case IR::IROps::OP_ADDNZCV:
              case IR::IROps::OP_TESTNZ:
              case IR::IROps::OP_TESTZ:
              case IR::IROps::OP_STOREPF:
              case IR::IROps::OP_STOREAF:
              case IR::IROps::OP_CARRYINVERT:
                break;
              case IR::IROps::OP_XOR:
              case IR::IROps::OP_NOT:
              case IR::IROps::OP_SUB:
              case IR::IROps::OP_SUBWITHFLAGS:
              case IR::IROps::OP_ADDWITHFLAGS:
              case IR::IROps::OP_ANDWITHFLAGS: {
                const IR::PhysicalRegister D(RNode);
                if (D.IsInvalid()) return false;
                if (D.AsRegClass() == IR::RegClass::GPRFixed && D.Reg < GuestGPRCount) {
                  return false;
                }
                break;
              }
              default:
                return false;
              }
              const uint8_t NArgs = IR::GetRAArgs(ROp->Op);
              for (uint8_t A = 0; A < NArgs; ++A) {
                const auto Arg = ROp->Args[A];
                if (Arg.IsInvalid()) continue;
                if (Arg.IsImmediate()) {
                  const IR::PhysicalRegister R(Arg);
                  if (R.IsInvalid()) continue;
                  if (R.AsRegClass() != IR::RegClass::GPR && R.AsRegClass() != IR::RegClass::GPRFixed) {
                    return false;
                  }
                } else {
                  const auto* AH = IR.GetOp<IR::IROp_Header>(Arg);
                  if (AH->Op == IR::IROps::OP_INLINECONSTANT || AH->Op == IR::IROps::OP_CONSTANT) {
                    continue;
                  }
                  const IR::Ref ANode = IR.GetNode(Arg);
                  bool InReplay = false;
                  for (const auto& [PN, PH] : Cand->ReplayNodes) {
                    if (PN == ANode) { InReplay = true; break; }
                  }
                  if (InReplay) continue;
                  const IR::PhysicalRegister R(ANode);
                  if (R.IsInvalid() ||
                      (R.AsRegClass() != IR::RegClass::GPR && R.AsRegClass() != IR::RegClass::GPRFixed)) {
                    return false;
                  }
                }
              }
              return true;
            };
            auto CollectReplaySrcLocals = [&](fextl::vector<uint32_t>& Out, bool SkipCompareNode = false) {
              Out.clear();
              for (const auto& [RNode, ROp] : Cand->ReplayNodes) {
                const uint8_t NArgs = IR::GetRAArgs(ROp->Op);
                for (uint8_t A = 0; A < NArgs; ++A) {
                  const auto Arg = ROp->Args[A];
                  if (Arg.IsInvalid()) continue;
                  IR::PhysicalRegister R {IR::RegClass::Invalid, 0};
                  if (Arg.IsImmediate()) {
                    R = IR::PhysicalRegister(Arg);
                  } else {
                    const auto* AH = IR.GetOp<IR::IROp_Header>(Arg);
                    if (AH->Op == IR::IROps::OP_INLINECONSTANT || AH->Op == IR::IROps::OP_CONSTANT) continue;
                    const IR::Ref ANode = IR.GetNode(Arg);
                    if (SkipCompareNode && ANode == Cand->CompareNode) continue;
                    bool InReplay = false;
                    for (const auto& [PN, PH] : Cand->ReplayNodes) {
                      if (PN == ANode) { InReplay = true; break; }
                    }
                    if (InReplay) continue;
                    R = IR::PhysicalRegister(ANode);
                  }
                  if (!R.IsInvalid() && (R.AsRegClass() == IR::RegClass::GPR ||
                                         (R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg <= 17u))) {
                    Out.push_back(LocalForRegister(R));
                  }
                }
              }
            };
            auto TryMatchSubConstInverse = [&](uint32_t& OutDstLocal, uint64_t& OutConst,
                                               uint32_t& OutWidth, uint32_t& OutCarryInvert) -> bool {
              if (!Cand->EmitCompareNoFlagsOnDeadNZCV || !Cand->CompareOp ||
                  Cand->CompareOp->Op != IR::IROps::OP_SUBWITHFLAGS) {
                return false;
              }
              if (Cand->CompareSize != IR::OpSize::i32Bit && Cand->CompareSize != IR::OpSize::i64Bit) {
                return false;
              }
              const uint32_t Width = (Cand->CompareSize == IR::OpSize::i32Bit) ? 32u : 64u;
              const auto Src1Reg = PhysicalRegForValue(IR, Cand->Cmp1);
              if (!Src1Reg.has_value() ||
                  !(Src1Reg->AsRegClass() == IR::RegClass::GPR ||
                    (Src1Reg->AsRegClass() == IR::RegClass::GPRFixed && Src1Reg->Reg < GuestGPRCount))) {
                return false;
              }
              if (Cand->Cmp2.IsInvalid() || Cand->Cmp2.IsImmediate()) {
                return false;
              }
              uint64_t CVal = 0;
              const auto* C2H = IR.GetOp<IR::IROp_Header>(Cand->Cmp2);
              if (C2H->Op == IR::IROps::OP_INLINECONSTANT) {
                CVal = IR.GetOp<IR::IROp_InlineConstant>(Cand->Cmp2)->Constant;
              } else if (C2H->Op == IR::IROps::OP_CONSTANT) {
                CVal = IR.GetOp<IR::IROp_Constant>(Cand->Cmp2)->Constant;
              } else {
                return false;
              }
              if (Width == 32u) {
                CVal = static_cast<uint32_t>(CVal);
              }
              const uint32_t DstLocal = LocalForRegister(*Src1Reg);
              const IR::PhysicalRegister CD(Cand->CompareNode);
              if (CD.IsInvalid()) {
                return false;
              }
              const bool DirectDst = (CD == *Src1Reg);
              bool SawDstStore = DirectDst;
              const auto CurBlockOps = BlockTermOps(BlockIndex);
              for (size_t OpIdx = Cand->TriggerIdx + 1;
                   OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
                if (Cand->ShouldSkip(OpIdx)) continue;
                const auto [CN, CH] = CurBlockOps[OpIdx];
                if (CH->Op == IR::IROps::OP_GUESTOPCODE || CH->Op == IR::IROps::OP_INLINECONSTANT ||
                    CH->Op == IR::IROps::OP_CONSTANT || CH->Op == IR::IROps::OP_INVALIDATEFLAGS ||
                    CH->Op == IR::IROps::OP_BEGINBLOCK || CH->Op == IR::IROps::OP_ENDBLOCK) {
                  continue;
                }
                if (!DirectDst && CH->Op == IR::IROps::OP_STOREREGISTER) {
                  const auto* SR = IR.GetOp<IR::IROp_StoreRegister>(CN);
                  const IR::PhysicalRegister D(CN);
                  if (D == *Src1Reg && !SR->Value.IsInvalid() && !SR->Value.IsImmediate() &&
                      IR.GetNode(SR->Value) == Cand->CompareNode) {
                    if (SawDstStore) return false;
                    SawDstStore = true;
                    continue;
                  }
                }
                if (IR::GetHasDest(CH->Op) || CH->Op == IR::IROps::OP_STOREREGISTER) {
                  const IR::PhysicalRegister D(CN);
                  if (!D.IsInvalid() && (D.AsRegClass() == IR::RegClass::GPR ||
                                         (D.AsRegClass() == IR::RegClass::GPRFixed && D.Reg <= 17u))) {
                    if (LocalForRegister(D) == DstLocal) return false;
                  }
                }
              }
              if (!SawDstStore) return false;
              uint32_t CarryInvert = 0;
              for (const auto& [RN, RH] : Cand->ReplayNodes) {
                (void)RN;
                if (RH->Op == IR::IROps::OP_CARRYINVERT) {
                  CarryInvert ^= 1u;
                }
              }
              OutDstLocal = DstLocal;
              OutConst = CVal;
              OutWidth = Width;
              OutCarryInvert = CarryInvert;
              return true;
            };
            auto CheckSuccColdEdge = [&](int32_t SuccBi, int32_t OtherSuccBi, uint8_t& EdgeMask, uint8_t& EdgeDefer) {
              if (SuccBi < 0 || static_cast<size_t>(SuccBi) >= Blocks.size()) {
                return;
              }
              const auto SOps = std::span<const std::pair<IR::Ref, const IR::IROp_Header*>>(Scratch.AllOps).subspan(Blocks[SuccBi].OpStart, Blocks[SuccBi].OpTermLen);
              uint8_t EffEdgeMask = EdgeMask;
              // Z3-w281: When SuccBi is single-pred and EdgeMask still carries NZCV solely
              // because OP_WASMCHECKALIGNMENT conservatively demands FlagBit_All in
              // ComputeFlagsLiveIn, determine which flags SuccBi provably overwrites on
              // its non-fault path before any non-cold-replay flag read or exit.
              if ((EffEdgeMask & FlagBit_NZCV) != 0 && EdgeDefer == 0 && BlockPredCount[SuccBi] == 1) {
                uint8_t WrittenBeforeRead = 0;
                uint8_t ReadBeforeWrite = 0;
                bool SawAlignCheck = false;
                for (const auto& [SN, SH] : SOps) {
                  uint8_t ReadMask = 0;
                  uint8_t DefMask = 0;
                  switch (SH->Op) {
                  case IR::IROps::OP_WASMCHECKALIGNMENT:
                    SawAlignCheck = true;
                    break;
                  case IR::IROps::OP_LOADMEM:
                  case IR::IROps::OP_LOADMEMPAIR:
                  case IR::IROps::OP_LOADMEMTSO:
                  case IR::IROps::OP_WASMLOADMEM:
                  case IR::IROps::OP_WASMLOADMEMTSO:
                  case IR::IROps::OP_STOREMEM:
                  case IR::IROps::OP_STOREMEMPAIR:
                  case IR::IROps::OP_STOREMEMTSO:
                  case IR::IROps::OP_PUSH:
                  case IR::IROps::OP_POP:
                  case IR::IROps::OP_PUSHTWO:
                  case IR::IROps::OP_POPTWO:
                  case IR::IROps::OP_VLOADVECTORELEMENT:
                  case IR::IROps::OP_VSTOREVECTORELEMENT:
                  case IR::IROps::OP_VLOADNONTEMPORAL:
                  case IR::IROps::OP_VSTORENONTEMPORAL:
                  case IR::IROps::OP_VSTORENONTEMPORALPAIR:
                    break;
                  case IR::IROps::OP_JUMP: {
                    const auto* J = IR.GetOp<IR::IROp_Jump>(SN);
                    const int32_t Tgt = BlockIndexByNode.Find(J->TargetBlock.ID().Value);
                    ReadMask = (Tgt >= 0 && static_cast<size_t>(Tgt) < FlagsLiveIn.size())
                                 ? FlagsLiveIn[Tgt]
                                 : FlagBit_All;
                    break;
                  }
                  case IR::IROps::OP_CONDJUMP: {
                    const auto* J = IR.GetOp<IR::IROp_CondJump>(SN);
                    if (J->FromNZCV) ReadMask = static_cast<uint8_t>(ReadMask | FlagBit_NZCV);
                    const int32_t TTgt = BlockIndexByNode.Find(J->TrueBlock.ID().Value);
                    const int32_t FTgt = BlockIndexByNode.Find(J->FalseBlock.ID().Value);
                    ReadMask = static_cast<uint8_t>(ReadMask |
                               ((TTgt >= 0 && static_cast<size_t>(TTgt) < FlagsLiveIn.size())
                                  ? FlagsLiveIn[TTgt] : FlagBit_All));
                    ReadMask = static_cast<uint8_t>(ReadMask |
                               ((FTgt >= 0 && static_cast<size_t>(FTgt) < FlagsLiveIn.size())
                                  ? FlagsLiveIn[FTgt] : FlagBit_All));
                    break;
                  }
                  case IR::IROps::OP_EXITFUNCTION:
                  case IR::IROps::OP_BREAK:
                  case IR::IROps::OP_CPUID:
                  case IR::IROps::OP_CALLBACKRETURN:
                  case IR::IROps::OP_SYSCALL:
                  case IR::IROps::OP_WASMSYSCALL:
                  case IR::IROps::OP_THUNK:
                  case IR::IROps::OP_MEMSET:
                  case IR::IROps::OP_MEMCPY:
                  case IR::IROps::OP_WASMREPMEMSET32:
                  case IR::IROps::OP_WASMREPMEMCPY32:
                  case IR::IROps::OP_RMWHANDLE:
                  case IR::IROps::OP_ATOMICSWAP:
                  case IR::IROps::OP_ATOMICFETCHADD:
                  case IR::IROps::OP_ATOMICFETCHSUB:
                  case IR::IROps::OP_ATOMICFETCHAND:
                  case IR::IROps::OP_ATOMICFETCHCLR:
                  case IR::IROps::OP_ATOMICFETCHOR:
                  case IR::IROps::OP_ATOMICFETCHXOR:
                  case IR::IROps::OP_ATOMICFETCHNEG:
                  case IR::IROps::OP_DIV:
                  case IR::IROps::OP_UDIV:
                  case IR::IROps::OP_CAS:
                  case IR::IROps::OP_CASPAIR:
                  case IR::IROps::OP_WASMCHECKXSTATE:
                  case IR::IROps::OP_WASMCHECKX87PENDINGINVALID:
                  case IR::IROps::OP_WASMX87WAIT:
                  case IR::IROps::OP_WASMCHECKMXCSR:
                  case IR::IROps::OP_LOADCONTEXTINDEXED:
                  case IR::IROps::OP_STORECONTEXTINDEXED:
                  case IR::IROps::OP_CONTEXTCLEAR:
                    ReadMask = FlagBit_All;
                    break;
                  case IR::IROps::OP_LOADCONTEXT: {
                    const auto* Load = IR.GetOp<IR::IROp_LoadContext>(SN);
                    if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(SH->Size))) {
                      ReadMask = FlagBit_All;
                    }
                    break;
                  }
                  case IR::IROps::OP_LOADCONTEXTPAIR: {
                    const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(SN);
                    if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(SH->Size) * 2)) {
                      ReadMask = FlagBit_All;
                    }
                    break;
                  }
                  case IR::IROps::OP_SUBNZCV:
                  case IR::IROps::OP_ADDNZCV:
                  case IR::IROps::OP_TESTNZ:
                  case IR::IROps::OP_TESTZ:
                  case IR::IROps::OP_ANDWITHFLAGS:
                  case IR::IROps::OP_SUBWITHFLAGS:
                  case IR::IROps::OP_ADDWITHFLAGS:
                  case IR::IROps::OP_STORENZCV:
                  case IR::IROps::OP_FCMP:
                    DefMask = FlagBit_NZCV;
                    break;
                  case IR::IROps::OP_STOREPF:
                    DefMask = FlagBit_PF;
                    break;
                  case IR::IROps::OP_STOREAF:
                    DefMask = FlagBit_AF;
                    break;
                  case IR::IROps::OP_CARRYINVERT:
                  case IR::IROps::OP_ADCNZCV:
                  case IR::IROps::OP_SBBNZCV:
                  case IR::IROps::OP_ADCWITHFLAGS:
                  case IR::IROps::OP_SBBWITHFLAGS:
                  case IR::IROps::OP_CONDSUBNZCV:
                  case IR::IROps::OP_CONDADDNZCV:
                  case IR::IROps::OP_RMIFNZCV:
                  case IR::IROps::OP_SETSMALLNZV:
                  case IR::IROps::OP_AXFLAG:
                  case IR::IROps::OP_CMPPAIRZ:
                    ReadMask = FlagBit_NZCV;
                    DefMask = FlagBit_NZCV;
                    break;
                  case IR::IROps::OP_LOADNZCV:
                  case IR::IROps::OP_SELECT:
                  case IR::IROps::OP_NZCVSELECT:
                  case IR::IROps::OP_NZCVSELECTINCREMENT:
                  case IR::IROps::OP_NZCVSELECTV:
                  case IR::IROps::OP_NEG:
                  case IR::IROps::OP_ADC:
                  case IR::IROps::OP_SBB:
                  case IR::IROps::OP_ADCZERO:
                  case IR::IROps::OP_ADCZEROWITHFLAGS:
                  case IR::IROps::OP_SHIFTFLAGS:
                  case IR::IROps::OP_ROTATEFLAGS:
                    ReadMask = FlagBit_NZCV;
                    break;
                  case IR::IROps::OP_LOADPF:
                  case IR::IROps::OP_PARITY:
                    ReadMask = FlagBit_PF;
                    break;
                  case IR::IROps::OP_LOADAF:
                    ReadMask = FlagBit_AF;
                    break;
                  default:
                    break;
                  }
                  if (ReadMask != 0) {
                    ReadBeforeWrite = static_cast<uint8_t>(ReadBeforeWrite | (ReadMask & ~WrittenBeforeRead));
                  }
                  if (DefMask != 0) {
                    WrittenBeforeRead = static_cast<uint8_t>(WrittenBeforeRead | (DefMask & ~ReadBeforeWrite));
                  }
                }
                if (SawAlignCheck && (WrittenBeforeRead & FlagBit_NZCV) != 0 &&
                    (ReadBeforeWrite & FlagBit_NZCV) == 0) {
                  EffEdgeMask = static_cast<uint8_t>(EffEdgeMask & ~WrittenBeforeRead);
                }
              }
              const uint8_t Missing = static_cast<uint8_t>(FlagBit_All & ~EffEdgeMask);
              if (Missing == 0) {
                return;
              }
              const bool ReducedEdgeMask = (EffEdgeMask != EdgeMask);
              uint8_t StillMissing = Missing;
              uint8_t FaultMissing = 0;
              bool NeedsMemFault = false;
              bool HasUnsafeMem = false;
              for (const auto& [SN, SH] : SOps) {
                switch (SH->Op) {
                case IR::IROps::OP_LOADMEM:
                case IR::IROps::OP_LOADMEMPAIR:
                case IR::IROps::OP_LOADMEMTSO:
                case IR::IROps::OP_WASMLOADMEM:
                case IR::IROps::OP_WASMLOADMEMTSO:
                case IR::IROps::OP_STOREMEM:
                case IR::IROps::OP_STOREMEMPAIR:
                case IR::IROps::OP_STOREMEMTSO:
                case IR::IROps::OP_PUSH:
                case IR::IROps::OP_POP:
                case IR::IROps::OP_PUSHTWO:
                case IR::IROps::OP_POPTWO:
                case IR::IROps::OP_VLOADVECTORELEMENT:
                case IR::IROps::OP_VSTOREVECTORELEMENT:
                case IR::IROps::OP_VLOADNONTEMPORAL:
                case IR::IROps::OP_VSTORENONTEMPORAL:
                case IR::IROps::OP_VSTORENONTEMPORALPAIR:
                case IR::IROps::OP_WASMCHECKALIGNMENT:
                  if (StillMissing != 0) {
                    NeedsMemFault = true;
                    FaultMissing = static_cast<uint8_t>(FaultMissing | StillMissing);
                  }
                  break;
                case IR::IROps::OP_CAS:
                case IR::IROps::OP_CASPAIR:
                case IR::IROps::OP_VLOADVECTORMASKED:
                case IR::IROps::OP_WASMLOADVECTORMASKED:
                case IR::IROps::OP_VSTOREVECTORMASKED:
                case IR::IROps::OP_VLOADVECTORGATHERMASKED:
                case IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS:
                case IR::IROps::OP_CACHELINEZERO:
                case IR::IROps::OP_CACHELINECLEAR:
                case IR::IROps::OP_CACHELINECLEAN:
                case IR::IROps::OP_WASMCHECKXSTATE:
                case IR::IROps::OP_WASMCHECKX87PENDINGINVALID:
                case IR::IROps::OP_WASMX87WAIT:
                case IR::IROps::OP_WASMCHECKMXCSR:
                  if (StillMissing != 0) {
                    NeedsMemFault = true;
                    HasUnsafeMem = true;
                    FaultMissing = static_cast<uint8_t>(FaultMissing | StillMissing);
                  }
                  break;
                case IR::IROps::OP_DIV:
                case IR::IROps::OP_UDIV:
                case IR::IROps::OP_SYSCALL:
                case IR::IROps::OP_WASMSYSCALL:
                case IR::IROps::OP_CPUID:
                case IR::IROps::OP_BREAK:
                case IR::IROps::OP_THUNK:
                case IR::IROps::OP_CALLBACKRETURN:
                case IR::IROps::OP_EXITFUNCTION:
                  if (StillMissing != 0) {
                    NeedsMemFault = true;
                    HasUnsafeMem = true;
                    FaultMissing = static_cast<uint8_t>(FaultMissing | StillMissing);
                  }
                  break;
                case IR::IROps::OP_SUBNZCV:
                case IR::IROps::OP_ADDNZCV:
                case IR::IROps::OP_TESTNZ:
                case IR::IROps::OP_TESTZ:
                case IR::IROps::OP_ANDWITHFLAGS:
                case IR::IROps::OP_SUBWITHFLAGS:
                case IR::IROps::OP_ADDWITHFLAGS:
                case IR::IROps::OP_STORENZCV:
                case IR::IROps::OP_FCMP:
                  StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_NZCV);
                  break;
                case IR::IROps::OP_STOREPF:
                  StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_PF);
                  break;
                case IR::IROps::OP_STOREAF:
                  StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_AF);
                  break;
                default:
                  break;
                }
                if (StillMissing == 0) break;
              }
              if (!NeedsMemFault) {
                return;
              }
              bool CanColdReplay = !HasUnsafeMem && EdgeDefer == 0;
              bool UseSubAssignInverse = false;
              uint32_t InvDstLocal = 0;
              uint64_t InvConst = 0;
              uint32_t InvWidth = 64;
              uint32_t InvCarryInvert = 0;
              if (CanColdReplay) {
                fextl::vector<uint32_t> OwnSrcLocals;
                CollectReplaySrcLocals(OwnSrcLocals, /*SkipCompareNode=*/true);
                auto AddCmpArgLocal = [&](IR::OrderedNodeWrapper Arg) {
                  if (Arg.IsInvalid()) return;
                  IR::PhysicalRegister R {IR::RegClass::Invalid, 0};
                  if (Arg.IsImmediate()) {
                    R = IR::PhysicalRegister(Arg);
                  } else {
                    const auto* AH = IR.GetOp<IR::IROp_Header>(Arg);
                    if (AH->Op == IR::IROps::OP_INLINECONSTANT || AH->Op == IR::IROps::OP_CONSTANT) return;
                    R = IR::PhysicalRegister(IR.GetNode(Arg));
                  }
                  if (!R.IsInvalid() && (R.AsRegClass() == IR::RegClass::GPR ||
                                         (R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg <= 17u))) {
                    OwnSrcLocals.push_back(LocalForRegister(R));
                  }
                };
                AddCmpArgLocal(Cand->Cmp1);
                AddCmpArgLocal(Cand->Cmp2);
                auto ClobbersSrc = [&](uint32_t DL) -> bool {
                  for (uint32_t SL : OwnSrcLocals) {
                    if (SL == DL) return true;
                  }
                  return false;
                };
                if (Cand->EmitCompareNoFlagsOnDeadNZCV) {
                  const IR::PhysicalRegister CD(Cand->CompareNode);
                  if (!CD.IsInvalid() && (CD.AsRegClass() == IR::RegClass::GPR ||
                                          (CD.AsRegClass() == IR::RegClass::GPRFixed && CD.Reg <= 17u))) {
                    const uint32_t CDL = LocalForRegister(CD);
                    const bool IsSelfPF = CD.AsRegClass() == IR::RegClass::GPRFixed && CD.Reg == GuestPFRegister;
                    if (!IsSelfPF) {
                      if (ClobbersSrc(CDL)) CanColdReplay = false;
                    } else {
                      auto CmpArgIsPF = [&](IR::OrderedNodeWrapper Arg) -> bool {
                        if (Arg.IsInvalid()) return false;
                        IR::PhysicalRegister R {IR::RegClass::Invalid, 0};
                        if (Arg.IsImmediate()) {
                          R = IR::PhysicalRegister(Arg);
                        } else {
                          const auto* AH = IR.GetOp<IR::IROp_Header>(Arg);
                          if (AH->Op == IR::IROps::OP_INLINECONSTANT || AH->Op == IR::IROps::OP_CONSTANT) return false;
                          R = IR::PhysicalRegister(IR.GetNode(Arg));
                        }
                        return !R.IsInvalid() && R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg == GuestPFRegister;
                      };
                      if (CmpArgIsPF(Cand->Cmp1) || CmpArgIsPF(Cand->Cmp2)) CanColdReplay = false;
                    }
                  }
                }
                if (CanColdReplay) {
                  // Guard against non-skipped ops between TriggerIdx+1 and CondJumpIdx
                  // (e.g. StoreRegister rdi = CompareNode for `sub rdi, rcx; jge`) overwriting
                  // a source register needed by cold-edge flag replay.
                  const auto CurBlockOps = BlockTermOps(BlockIndex);
                  for (size_t OpIdx = Cand->TriggerIdx + 1; OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
                    if (Cand->ShouldSkip(OpIdx)) continue;
                    const auto [CN, CH] = CurBlockOps[OpIdx];
                    if (IR::GetHasDest(CH->Op) || CH->Op == IR::IROps::OP_STOREREGISTER) {
                      const IR::PhysicalRegister D(CN);
                      if (!D.IsInvalid() && (D.AsRegClass() == IR::RegClass::GPR ||
                                             (D.AsRegClass() == IR::RegClass::GPRFixed && D.Reg <= 17u))) {
                        if (ClobbersSrc(LocalForRegister(D))) {
                          CanColdReplay = false;
                          break;
                        }
                      }
                    }
                  }
                }
                if (!CanColdReplay && BlockPredCount[SuccBi] == 1 && (Missing & FlagBit_NZCV) != 0 &&
                    TryMatchSubConstInverse(InvDstLocal, InvConst, InvWidth, InvCarryInvert)) {
                  CanColdReplay = true;
                  UseSubAssignInverse = true;
                }
              }
              if (CanColdReplay) {
                for (const auto& [RN, RH] : Cand->ReplayNodes) {
                  if (UseSubAssignInverse && RN == Cand->CompareNode) {
                    continue;
                  }
                  if (!IsReplayOpPureSafe(RN, RH)) { CanColdReplay = false; break; }
                }
              }
              // Allow either a single-pred successor OR a classic 2-pred diamond join
              // (if (cond) { body } join:) where `body` is single-pred from us, defines
              // no flags, jumps unconditionally to `join`, and does not clobber ReplayNodes sources.
              if (CanColdReplay && BlockPredCount[SuccBi] != 1) {
                bool IsCleanDiamond = false;
                if (!UseSubAssignInverse && BlockPredCount[SuccBi] == 2 && OtherSuccBi >= 0 &&
                    static_cast<size_t>(OtherSuccBi) < Blocks.size() &&
                    BlockPredCount[OtherSuccBi] == 1 && OtherSuccBi != SuccBi) {
                  fextl::vector<uint32_t> SrcLocals;
                  CollectReplaySrcLocals(SrcLocals);
                  const auto OOps = std::span<const std::pair<IR::Ref, const IR::IROp_Header*>>(Scratch.AllOps).subspan(Blocks[OtherSuccBi].OpStart, Blocks[OtherSuccBi].OpTermLen);
                  bool Ok = true;
                  bool JumpsToSucc = false;
                  for (const auto& [ON, OH] : OOps) {
                    switch (OH->Op) {
                    case IR::IROps::OP_JUMP: {
                      const auto* J = IR.GetOp<IR::IROp_Jump>(ON);
                      const int32_t Tgt = BlockIndexByNode.Find(J->TargetBlock.ID().Value);
                      if (Tgt == SuccBi) JumpsToSucc = true; else Ok = false;
                      break;
                    }
                    case IR::IROps::OP_CONDJUMP:
                    case IR::IROps::OP_EXITFUNCTION:
                    case IR::IROps::OP_BREAK:
                    case IR::IROps::OP_CPUID:
                    case IR::IROps::OP_SYSCALL:
                    case IR::IROps::OP_WASMSYSCALL:
                    case IR::IROps::OP_THUNK:
                    case IR::IROps::OP_CALLBACKRETURN:
                    case IR::IROps::OP_CAS:
                    case IR::IROps::OP_CASPAIR:
                    case IR::IROps::OP_SUBNZCV:
                    case IR::IROps::OP_ADDNZCV:
                    case IR::IROps::OP_TESTNZ:
                    case IR::IROps::OP_TESTZ:
                    case IR::IROps::OP_ANDWITHFLAGS:
                    case IR::IROps::OP_SUBWITHFLAGS:
                    case IR::IROps::OP_ADDWITHFLAGS:
                    case IR::IROps::OP_STORENZCV:
                    case IR::IROps::OP_STOREPF:
                    case IR::IROps::OP_STOREAF:
                    case IR::IROps::OP_FCMP:
                    case IR::IROps::OP_CARRYINVERT:
                    case IR::IROps::OP_ADCNZCV:
                    case IR::IROps::OP_SBBNZCV:
                    case IR::IROps::OP_ADCWITHFLAGS:
                    case IR::IROps::OP_SBBWITHFLAGS:
                    case IR::IROps::OP_RMIFNZCV:
                    case IR::IROps::OP_AXFLAG:
                    case IR::IROps::OP_DIV:
                    case IR::IROps::OP_UDIV:
                      Ok = false;
                      break;
                    default:
                      break;
                    }
                    if (!Ok) break;
                    if (IR::GetHasDest(OH->Op) || OH->Op == IR::IROps::OP_STOREREGISTER) {
                      const IR::PhysicalRegister D(ON);
                      if (!D.IsInvalid() && (D.AsRegClass() == IR::RegClass::GPR ||
                                             (D.AsRegClass() == IR::RegClass::GPRFixed && D.Reg <= 17u))) {
                        const uint32_t DL = LocalForRegister(D);
                        for (uint32_t SL : SrcLocals) {
                          if (SL == DL) { Ok = false; break; }
                        }
                      }
                    }
                    if (!Ok) break;
                  }
                  IsCleanDiamond = Ok && JumpsToSucc;
                }
                if (!IsCleanDiamond) CanColdReplay = false;
              }
              if (CanColdReplay) {
                fextl::vector<uint32_t> SrcLocals;
                if (UseSubAssignInverse) {
                  SrcLocals.push_back(InvDstLocal);
                } else {
                  CollectReplaySrcLocals(SrcLocals);
                }
                uint8_t M = Missing;
                bool Clobbered = false;
                for (const auto& [SN, SH] : SOps) {
                  switch (SH->Op) {
                  case IR::IROps::OP_LOADMEM:
                  case IR::IROps::OP_LOADMEMPAIR:
                  case IR::IROps::OP_LOADMEMTSO:
                  case IR::IROps::OP_WASMLOADMEM:
                  case IR::IROps::OP_WASMLOADMEMTSO:
                  case IR::IROps::OP_STOREMEM:
                  case IR::IROps::OP_STOREMEMPAIR:
                  case IR::IROps::OP_STOREMEMTSO:
                  case IR::IROps::OP_PUSH:
                  case IR::IROps::OP_POP:
                  case IR::IROps::OP_PUSHTWO:
                  case IR::IROps::OP_POPTWO:
                  case IR::IROps::OP_VLOADVECTORELEMENT:
                  case IR::IROps::OP_VSTOREVECTORELEMENT:
                  case IR::IROps::OP_VLOADNONTEMPORAL:
                  case IR::IROps::OP_VSTORENONTEMPORAL:
                  case IR::IROps::OP_VSTORENONTEMPORALPAIR:
                  case IR::IROps::OP_WASMCHECKALIGNMENT:
                    if (M != 0 && (Clobbered ||
                                   (UseSubAssignInverse &&
                                    ((M & FlagBit_NZCV) == 0 ||
                                     ((M & FlagBit_AF) != 0 && (M & FlagBit_PF) == 0))))) {
                      CanColdReplay = false;
                    }
                    break;
                  case IR::IROps::OP_SUBNZCV:
                  case IR::IROps::OP_ADDNZCV:
                  case IR::IROps::OP_TESTNZ:
                  case IR::IROps::OP_TESTZ:
                  case IR::IROps::OP_ANDWITHFLAGS:
                  case IR::IROps::OP_SUBWITHFLAGS:
                  case IR::IROps::OP_ADDWITHFLAGS:
                  case IR::IROps::OP_STORENZCV:
                  case IR::IROps::OP_FCMP:
                    M = static_cast<uint8_t>(M & ~FlagBit_NZCV);
                    break;
                  case IR::IROps::OP_STOREPF:
                    M = static_cast<uint8_t>(M & ~FlagBit_PF);
                    break;
                  case IR::IROps::OP_STOREAF:
                    M = static_cast<uint8_t>(M & ~FlagBit_AF);
                    break;
                  default:
                    break;
                  }
                  if (M == 0 || !CanColdReplay) break;
                  if (IR::GetHasDest(SH->Op) || SH->Op == IR::IROps::OP_STOREREGISTER) {
                    const IR::PhysicalRegister D(SN);
                    if (!D.IsInvalid() && (D.AsRegClass() == IR::RegClass::GPR ||
                                           (D.AsRegClass() == IR::RegClass::GPRFixed && D.Reg <= 17u))) {
                      const uint32_t DL = LocalForRegister(D);
                      for (uint32_t SL : SrcLocals) {
                        if (SL == DL) { Clobbered = true; break; }
                      }
                    }
                  }
                }
              }
              if (CanColdReplay) {
                EdgeMask = EffEdgeMask;
                ColdEdgeFlagReplayPlan Plan;
                Plan.MissingMask = Missing;
                Plan.ReplayNodes = Cand->ReplayNodes;
                Plan.UseSubAssignInverse = UseSubAssignInverse;
                Plan.InvDstLocal = InvDstLocal;
                Plan.InvConst = InvConst;
                Plan.InvWidth = InvWidth;
                Plan.InvCarryInvert = InvCarryInvert;
                if (BlockColdEdgeFlagReplays.empty()) {
                  BlockColdEdgeFlagReplays.resize(Blocks.size());
                }
                BlockColdEdgeFlagReplays[SuccBi] = std::move(Plan);
              } else if (!ReducedEdgeMask) {
                EdgeMask = static_cast<uint8_t>(EdgeMask | FaultMissing);
                if (EdgeDefer != 0) {
                  EdgeMask = static_cast<uint8_t>(EdgeMask | FlagBit_NZCV);
                  EdgeDefer = 0;
                }
              }
            };
            CheckSuccColdEdge(TIdx, FIdx, TLive, TDefer);
            CheckSuccColdEdge(FIdx, TIdx, FLive, FDefer);
            BothNZCVDead = !HasInlineableSyscall && EntryPointTargets.size() <= 96 &&
                           (TLive & FlagBit_NZCV) == 0 && (FLive & FlagBit_NZCV) == 0;
            OneSidedNZCV = ((TLive & FlagBit_NZCV) == 0) != ((FLive & FlagBit_NZCV) == 0);
          }
#endif
        }
        if (BothNZCVDead || OneSidedNZCV) {
          Cand->ReplayMaskOnTrue = TLive;
          Cand->ReplayMaskOnFalse = FLive;
          Cand->DeferExtRetOnTrue = TDefer;
          Cand->DeferExtRetOnFalse = FDefer;
          if (TDefer != 0) {
            RegionDeferredExtRetFlagKinds |= static_cast<uint8_t>(1u << TDefer);
          }
          if (FDefer != 0) {
            RegionDeferredExtRetFlagKinds |= static_cast<uint8_t>(1u << FDefer);
          }
          if (BlockDeferredCondTails.empty()) {
            BlockDeferredCondTails.resize(Blocks.size());
          }
          BlockDeferredCondTails[BlockIndex] = std::move(Cand);
        }
      }
    }
  }
  if (RegionDeferredExtRetFlagKinds != 0) {
    DirtyRegisters.NZCV = true;
  }

  if (PhaseProf) {
    PhaseProf->IrDefCondTablesNs += PhaseProfileNowNs() - ProfDefT0;
  }
  const uint64_t ProfTempT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  auto& TempGPRLiveOut = Scratch.TempGPRLiveOut;
  TempGPRLiveOut.clear();
  if (!CheckTF) {
    if (Blocks.size() == 1 && Blocks[0].SelfLoopBranch == nullptr && InternalExitTarget[0] < 0 &&
        BlockReturnTargets[0].empty() && BlockDirectJumpTables.empty()) {
      const IR::IROps Term = Blocks[0].TermOp;
      if (Term == IR::IROps::OP_EXITFUNCTION || Term == IR::IROps::OP_BREAK ||
          Term == IR::IROps::OP_CPUID || Term == IR::IROps::OP_CALLBACKRETURN ||
          Term == IR::IROps::OP_SYSCALL || Term == IR::IROps::OP_WASMSYSCALL ||
          Term == IR::IROps::OP_THUNK) {
        TempGPRLiveOut.assign(1, 0u);
      }
    } else {
      ComputeTempGPRLiveOut(IR, Blocks, BlockIndexByNode, InternalExitTarget,
                            Scratch.AllOps, BlockReturnTargets, BlockDirectJumpTables, TempGPRLiveOut);
    }
  }
  if (PhaseProf) {
    PhaseProf->IrTempGprLiveNs += PhaseProfileNowNs() - ProfTempT0;
  }

  auto& SelfReturnCallRelocs = Scratch.SelfReturnCallRelocs;
  SelfReturnCallRelocs.clear();
  auto& ColdRetRelocs = Scratch.ColdRetRelocs;
  auto& TailProbeRelocs = Scratch.TailProbeRelocs;
  TailProbeRelocs.clear();
  WasmPrivateGlobalMICTracker PrivateGlobalMIC {};
  PrivateGlobalMIC.BaseIndex = SystemImports.PrivateGlobalBase;
  WasmPrivateGlobalMICTracker* ActivePrivateGlobalMIC =
    SystemImports.EnablePrivateGlobalMIC ? &PrivateGlobalMIC : nullptr;
  // C3-w187 + C3-w195: Enable 4-way private MIC (12 globals/exit <= MaxGlobals=24u)
  // when the module has 1 return exit, OR 2 return exits and 0 non-return exits
  // (2 * 12 == 24 exact fit; zero starvation of multi-const or >=3-exit blocks like py_json/py_re).
  uint32_t ModuleReturnExitCount = 0;
  uint32_t ModuleNonReturnExitCount = 0;
  if (ActivePrivateGlobalMIC != nullptr) {
    for (const auto& B : Blocks) {
      if (B.TermOp == IR::IROps::OP_EXITFUNCTION && B.TermNode != nullptr) {
        if (IR.GetOp<IR::IROp_ExitFunction>(B.TermNode)->Hint == IR::BranchHint::Return) {
          ++ModuleReturnExitCount;
        } else {
          ++ModuleNonReturnExitCount;
        }
      }
    }
  }
  const bool Enable4WayMIC =
    (ModuleReturnExitCount == 1u) ||
    (ModuleReturnExitCount == 2u && ModuleNonReturnExitCount == 0u);
  ScopedSingleReturnExitModule SingleRetScope(Enable4WayMIC);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  // H2-w234: XSAVE/XSAVE64/XSAVEOPT split component stores across conditional
  // basic blocks, so per-BB SplitStoreProbes misses XSTATE_BV (512) and AVX
  // (576..831). Pre-probe the full reachable XSAVE span right after the 64B
  // alignment check (and before any StoreIfFlagSet block writes to memory) so
  // misaligned #GP priority is preserved and P0(RW)/P1(RO) faults with 0 torn
  // bytes.
  using WasmXSaveEntryProbe = WasmXSaveEntryProbe;
  auto& XSaveEntryProbes = Scratch.XSaveEntryProbes;
  XSaveEntryProbes.clear();
  if (HasWasmCheckAlign64 && !SystemImports.DirectFlatGuestMemory && SystemImports.MemoryStore.has_value() &&
      !isolated_rmw() && !isolated_split_store()) {
    auto ResolveConstOff = [&](IR::OrderedNodeWrapper Off, IR::MemOffsetType Ty, uint8_t Scale,
                               int64_t& Out) -> bool {
      if (Off.IsInvalid()) {
        Out = 0;
        return true;
      }
      if (Off.IsImmediate()) {
        return false;
      }
      const auto* OH = IR.GetOp<IR::IROp_Header>(Off);
      uint64_t Raw = 0;
      if (OH->Op == IR::IROps::OP_INLINECONSTANT) {
        Raw = IR.GetOp<IR::IROp_InlineConstant>(Off)->Constant;
      } else if (OH->Op == IR::IROps::OP_CONSTANT) {
        Raw = IR.GetOp<IR::IROp_Constant>(Off)->Constant;
      } else {
        return false;
      }
      int64_t Ext = 0;
      switch (Ty) {
      case IR::MemOffsetType::SXTX: Ext = std::bit_cast<int64_t>(Raw); break;
      case IR::MemOffsetType::UXTW: Ext = static_cast<int64_t>(static_cast<uint32_t>(Raw)); break;
      case IR::MemOffsetType::SXTW: Ext = static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(Raw))); break;
      default: return false;
      }
      Out = Ext * static_cast<int64_t>(Scale);
      return true;
    };
    auto UnwrapAddConstOff = [&](IR::OrderedNodeWrapper Base, int64_t& OffBytes) {
      for (int Step = 0; Step < 2 && !Base.IsInvalid() && !Base.IsImmediate(); ++Step) {
        const auto* BH = IR.GetOp<IR::IROp_Header>(Base);
        if (BH->Op == IR::IROps::OP_COPY) {
          Base = IR.GetOp<IR::IROp_Copy>(Base)->Source;
        } else if (BH->Op == IR::IROps::OP_ADD && BH->Size == IR::OpSize::i64Bit) {
          const auto* Add = IR.GetOp<IR::IROp_Add>(Base);
          if (!Add->Src2.IsInvalid() && !Add->Src2.IsImmediate()) {
            const auto* SH = IR.GetOp<IR::IROp_Header>(Add->Src2);
            uint64_t AddC = 0;
            if (SH->Op == IR::IROps::OP_INLINECONSTANT) {
              AddC = IR.GetOp<IR::IROp_InlineConstant>(Add->Src2)->Constant;
              OffBytes += std::bit_cast<int64_t>(AddC);
              Base = Add->Src1;
              continue;
            } else if (SH->Op == IR::IROps::OP_CONSTANT) {
              AddC = IR.GetOp<IR::IROp_Constant>(Add->Src2)->Constant;
              OffBytes += std::bit_cast<int64_t>(AddC);
              Base = Add->Src1;
              continue;
            }
          }
          break;
        } else {
          break;
        }
      }
    };
    for (uint32_t BI = 0; BI < Blocks.size(); ++BI) {
      bool SawAlign64 = false;
      bool SawXStateCheck = false;
      bool SawStoreInEntry = false;
      IR::Ref AlignNode = nullptr;
      IR::OrderedNodeWrapper AlignAddr {};
      IR::Ref BfeNode = nullptr;
      IR::OrderedNodeWrapper MaskSrc {};
      bool HasXStateBv512 = false;
      bool HasAvx576 = false;
      for (auto [ScanNode, ScanOp] : IR.GetCode(Blocks[BI].Node)) {
        if (ScanOp->Op == IR::IROps::OP_GUESTOPCODE && SawAlign64) {
          break;
        }
        if (ScanOp->Op == IR::IROps::OP_WASMCHECKXSTATE) {
          SawXStateCheck = true;
          break;
        }
        if (!SawAlign64 && ScanOp->Op == IR::IROps::OP_WASMCHECKALIGNMENT) {
          const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(ScanNode);
          if (Al != nullptr && Al->Alignment == 64 && !Al->Addr.IsInvalid()) {
            SawAlign64 = true;
            AlignNode = ScanNode;
            AlignAddr = Al->Addr;
          }
          continue;
        }
        if (!SawAlign64) {
          continue;
        }
        if (ScanOp->Op == IR::IROps::OP_STOREMEM) {
          SawStoreInEntry = true;
          const auto* St = IR.GetOp<IR::IROp_StoreMem>(ScanNode);
          int64_t OffBytes = 0;
          if (St != nullptr && ResolveConstOff(St->Offset, St->OffsetType, St->OffsetScale, OffBytes)) {
            UnwrapAddConstOff(St->Addr, OffBytes);
            if (OffBytes == 512) HasXStateBv512 = true;
          }
        } else if (ScanOp->Op == IR::IROps::OP_STOREMEMPAIR) {
          SawStoreInEntry = true;
          const auto* Pair = IR.GetOp<IR::IROp_StoreMemPair>(ScanNode);
          if (Pair != nullptr) {
            int64_t OffBytes = static_cast<int64_t>(static_cast<int32_t>(Pair->Offset));
            UnwrapAddConstOff(Pair->Addr, OffBytes);
            if (OffBytes == 576) HasAvx576 = true;
          }
        } else if (!SawStoreInEntry && BfeNode == nullptr && ScanOp->Op == IR::IROps::OP_BFE) {
          const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(ScanNode);
          if (Bfe != nullptr && Bfe->lsb == 0 && Bfe->Width == 1 && !Bfe->Src.IsInvalid()) {
            BfeNode = ScanNode;
            MaskSrc = Bfe->Src;
          }
        }
      }
      if (!SawAlign64 || SawXStateCheck) {
        continue;
      }
      for (uint32_t BJ = BI + 1; BJ < Blocks.size(); ++BJ) {
        if (Blocks[BJ].Header->EntryPoint) {
          break;
        }
        bool Stop = false;
        for (auto [ScanNode, ScanOp] : IR.GetCode(Blocks[BJ].Node)) {
          if (ScanOp->Op == IR::IROps::OP_GUESTOPCODE ||
              ScanOp->Op == IR::IROps::OP_WASMCHECKXSTATE ||
              ScanOp->Op == IR::IROps::OP_WASMCHECKALIGNMENT) {
            Stop = true;
            break;
          }
          if (ScanOp->Op == IR::IROps::OP_STOREMEM) {
            const auto* St = IR.GetOp<IR::IROp_StoreMem>(ScanNode);
            int64_t OffBytes = 0;
            if (St != nullptr && ResolveConstOff(St->Offset, St->OffsetType, St->OffsetScale, OffBytes)) {
              UnwrapAddConstOff(St->Addr, OffBytes);
              if (OffBytes == 512) HasXStateBv512 = true;
            }
          } else if (ScanOp->Op == IR::IROps::OP_STOREMEMPAIR) {
            const auto* Pair = IR.GetOp<IR::IROp_StoreMemPair>(ScanNode);
            if (Pair != nullptr) {
              int64_t OffBytes = static_cast<int64_t>(static_cast<int32_t>(Pair->Offset));
              UnwrapAddConstOff(Pair->Addr, OffBytes);
              if (OffBytes == 576) HasAvx576 = true;
            }
          }
        }
        if (Stop) {
          break;
        }
      }
      if (!HasXStateBv512) {
        continue;
      }
      if (BfeNode != nullptr && HasAvx576) {
        XSaveEntryProbes.push_back(WasmXSaveEntryProbe{BfeNode, false, true, 832u, AlignAddr, MaskSrc});
      } else {
        XSaveEntryProbes.push_back(WasmXSaveEntryProbe{AlignNode, true, false, HasAvx576 ? 832u : 520u, AlignAddr, IR::OrderedNodeWrapper{}});
      }
    }
  }
#endif
  // H2-w295: Generalized zero-call inner MRU loop plans for ANY header block H
  // across LoopStartsAtEntry, SingleLoopHeaderMultiEntry, and UseDispatchTable.
  struct ZeroCallMruLoopPlan {
    uint32_t HeaderBlock = 0;
    uint32_t LastBlock = 0;
    uint32_t LoadBlock = 0;
    size_t LoadIdx = 0;
    bool IsDeferredSelfLoop = false;
    bool IsSplit = false;   // H2-w302: H has 1 load (StoreCount==0), H+1 has 1 load or 1 store
    size_t B1LoadIdx = 0;
    bool SingleMemOpInLoadBlock = false; // Z3-w261: LoadBlock has strictly 1 load and 0 stores
  };
  const bool MayPlanMru =
    UseBlockLabels && HasMruPageCache && HasHoistedPageCache &&
    !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
    !HasDeferredSyscallR11 && !SystemImports.DirectFlatGuestMemory &&
    FastMem.HoistTracker == nullptr && !HasDecodedSyscall &&
    EntryPointTargets.size() <= 64;
#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
  // H2-w324 (opt-in, default OFF): 4-block read-only diamond loop plan (e.g. Python
  // _sre ASCII lowercase scan 0x6433d6..0x6433f6):
  //   H:   0 memops, OP_CONDJUMP -> {H+1, exit >= H+4}
  //   H+1: 1 load (StoreCount==0, idempotent!), PredCount==1, OP_CONDJUMP -> {H+2, H+3}
  //   H+2: 1 load (StoreCount==0), PredCount==1, OP_JUMP -> H+3
  //   H+3: 0 memops, PredCount==2 (strictly from H+1 & H+2!), OP_CONDJUMP -> {H, exit >= H+4}
  struct ZeroCallMruRoDiamondPlan {
    uint32_t HeaderBlock = 0;
    uint32_t LastBlock = 0; // HeaderBlock + 3
    size_t B1LoadIdx = 0;
    size_t B2LoadIdx = 0;
  };
  thread_local fextl::vector<std::optional<ZeroCallMruRoDiamondPlan>> MruRoDiamondPlans;
  if (MruRoDiamondPlans.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<ZeroCallMruRoDiamondPlan>>().swap(MruRoDiamondPlans);
  }
  MruRoDiamondPlans.clear();
  if (MayPlanMru && Blocks.size() >= 4) {
    MruRoDiamondPlans.assign(Blocks.size(), std::nullopt);
  }
  auto IsReadOnlyBlockIdempotent = [&](IR::Ref BlockNode, size_t LoadIdx) -> bool {
    size_t Idx = 0;
    bool LiveInOverflow = false;
    std::array<uint32_t, 16> LiveInRaws {};
    size_t LiveInCount = 0;
    for (auto [Node, Header] : IR.GetCode(BlockNode)) {
      if (Idx++ < LoadIdx) {
        continue;
      }
      const uint8_t NumArgs = IR::GetRAArgs(Header->Op);
      for (uint8_t A = 0; A < NumArgs; ++A) {
        const auto Arg = Header->Args[A];
        if (Arg.IsInvalid()) continue;
        const IR::PhysicalRegister R = Arg.IsImmediate()
          ? IR::PhysicalRegister(Arg)
          : IR::PhysicalRegister(IR.GetNode(Arg));
        if (LiveInCount < LiveInRaws.size()) {
          LiveInRaws[LiveInCount++] = R.Raw;
        } else {
          LiveInOverflow = true;
        }
      }
      // C3-w163 / H2-w332 Gap 1: OP_STOREREGISTER writes a guest-context offset
      // (not PhysicalRegister(Node)); reject it and any NZCV/carry-invert/store op.
      switch (Header->Op) {
      case IR::IROps::OP_STOREREGISTER:
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_AXFLAG:
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_RMWHANDLE:
      case IR::IROps::OP_STOREMEM:
      case IR::IROps::OP_STOREMEMTSO:
      case IR::IROps::OP_STOREMEMPAIR:
        return false;
      default:
        break;
      }
      if (IR::GetHasDest(Header->Op)) {
        const IR::PhysicalRegister Dest(Node);
        if (LiveInOverflow) return false;
        for (size_t I = 0; I < LiveInCount; ++I) {
          if (LiveInRaws[I] == Dest.Raw) return false;
        }
      }
    }
    return true;
  };
#endif
  thread_local fextl::vector<std::optional<ZeroCallMruLoopPlan>> MruPlans;
  if (MruPlans.capacity() > CompileScratch::kVecCapLimit) {
    fextl::vector<std::optional<ZeroCallMruLoopPlan>>().swap(MruPlans);
  }
  MruPlans.clear();
  if (MayPlanMru) {
    for (uint32_t H = 0; H < Blocks.size(); ++H) {
      if (!BlockInLoop[H] || Blocks[H].TermOp != IR::IROps::OP_CONDJUMP ||
          !BlockReturnTargets[H].empty() ||
          MatchColdRetTail(IR, Blocks[H].Node).has_value()) {
        continue;
      }
      if (BlockGuestInsnCount[H] > 80u) {
        continue;
      }
      // Z2 W556: Allocate MruPlans lazily only when a candidate loop header exists.
      if (MruPlans.empty()) {
        MruPlans.assign(Blocks.size(), std::nullopt);
      }
      const auto HInfo = MatchZeroCallMruBlock(IR, Blocks[H].Node, IsRegisterOnlyOp);
      if (!HInfo.has_value()) {
        continue;
      }
      const auto* JH = IR.GetOp<IR::IROp_CondJump>(Blocks[H].TermNode);
      const int32_t TH = BlockIndexByNode.Find(JH->TrueBlock.ID().Value);
      const int32_t FH = BlockIndexByNode.Find(JH->FalseBlock.ID().Value);
      const int32_t HPlus1 = static_cast<int32_t>(H + 1);
      const auto MruLoadCountOk = [](const ZeroCallMruBlockInfo& I) noexcept {
        return (I.StoreCount == 0) ? (I.LoadCount >= 1 && I.LoadCount <= 8)
                                   : (I.LoadCount >= 1 && I.LoadCount <= 4);
      };
      // Case 1: 1-block self-loop at H (H2-w311: <= 8 read-only loads, or <= 4 mem ops with <= 2 stores).
      if (MruLoadCountOk(*HInfo) &&
          ((TH == static_cast<int32_t>(H) && FH >= HPlus1) ||
           (FH == static_cast<int32_t>(H) && TH >= HPlus1))) {
        if (H < BlockDeferredSelfLoopTails.size() && BlockDeferredSelfLoopTails[H].has_value()) {
          const auto& DT = *BlockDeferredSelfLoopTails[H];
          if (!(DT.IsSubAssign && RegionDeferredExtRetFlagKinds != 0) &&
              HInfo->LastMemIdx < DT.CondJumpIdx && !DT.ShouldSkip(HInfo->LoadIdx)) {
            MruPlans[H] = ZeroCallMruLoopPlan {
              H, H, H, HInfo->LoadIdx, true, false, 0,
              HInfo->LoadCount == 1 && HInfo->StoreCount == 0};
          }
        } else {
          const bool CondOk = H >= BlockDeferredCondTails.size() ||
                              !BlockDeferredCondTails[H].has_value() ||
                              HInfo->LastMemIdx < BlockDeferredCondTails[H]->TriggerIdx;
          if (CondOk) {
            MruPlans[H] = ZeroCallMruLoopPlan {
              H, H, H, HInfo->LoadIdx, false, false, 0,
              HInfo->LoadCount == 1 && HInfo->StoreCount == 0};
          }
        }
        continue;
      }
      if (H < BlockDeferredSelfLoopTails.size() && BlockDeferredSelfLoopTails[H].has_value()) {
        continue;
      }
      // Case 2: 2-block natural loop [H, H+1] (H2-w302: accepts both OP_CONDJUMP latch
      // and classic while-loop OP_JUMP->H latch; accepts single-block 1/2 mem ops OR
      // split [H: 1 load (no store), H+1: 1 load or 1 store]).
      const bool B1IsCond = (H + 1 < Blocks.size()) && (Blocks[H + 1].TermOp == IR::IROps::OP_CONDJUMP);
      const bool B1IsJump = (H + 1 < Blocks.size()) && (Blocks[H + 1].TermOp == IR::IROps::OP_JUMP);
      // H2-w319: Require H+1 to have NO external side-entry predecessors (only H -> H+1),
      // since the outer unused $B_{H+1} label is closed after H+1 (at B_{H+2}).
      if (H + 1 < Blocks.size() && !Blocks[H + 1].Header->EntryPoint &&
          !DispatchableBlock[H + 1] &&
          BlockPredCount[H + 1] == 1 &&
          (B1IsCond || B1IsJump) &&
          (H + 1 >= BlockDeferredSelfLoopTails.size() || !BlockDeferredSelfLoopTails[H + 1].has_value()) &&
          BlockReturnTargets[H + 1].empty() &&
          !MatchColdRetTail(IR, Blocks[H + 1].Node).has_value() &&
          ((TH == HPlus1 && FH >= HPlus1 + 1) || (FH == HPlus1 && TH >= HPlus1 + 1))) {
        bool B1BackToH = false;
        if (B1IsCond) {
          const auto* J1 = IR.GetOp<IR::IROp_CondJump>(Blocks[H + 1].TermNode);
          const int32_t T1 = BlockIndexByNode.Find(J1->TrueBlock.ID().Value);
          const int32_t F1 = BlockIndexByNode.Find(J1->FalseBlock.ID().Value);
          B1BackToH = ((T1 == static_cast<int32_t>(H) && F1 >= HPlus1 + 1) ||
                       (F1 == static_cast<int32_t>(H) && T1 >= HPlus1 + 1));
        } else {
          const auto* J1 = IR.GetOp<IR::IROp_Jump>(Blocks[H + 1].TermNode);
          B1BackToH = (BlockIndexByNode.Find(J1->TargetBlock.ID().Value) == static_cast<int32_t>(H));
        }
        if (!B1BackToH) {
          continue;
        }
        if (BlockGuestInsnCount[H] + BlockGuestInsnCount[H + 1] > 80u) {
          continue;
        }
        const auto B1Info = MatchZeroCallMruBlock(IR, Blocks[H + 1].Node, IsRegisterOnlyOp);
        if (!B1Info.has_value()) {
          continue;
        }
        const bool InH = MruLoadCountOk(*HInfo) && B1Info->LoadCount == 0;
        const bool InB1 = HInfo->LoadCount == 0 && MruLoadCountOk(*B1Info);
        // H2-w333 / C3-w163: Also allow SplitStoreLoad for _sre Rank 4 (0x64239e):
        //   H has strictly 1 store and 0 prior committed stores (LoadCount==1, StoreCount==1),
        //   H+1 has strictly 1 read load (LoadCount==1, StoreCount==0) and PredCount==1.
        const bool SplitReadFirst = (HInfo->LoadCount >= 1 && HInfo->LoadCount <= 2 && HInfo->StoreCount == 0 &&
                                     B1Info->LoadCount >= 1 && B1Info->LoadCount <= 2 &&
                                     (HInfo->LoadCount + B1Info->LoadCount) <= 4);
        const bool SplitStoreLoad = (HInfo->LoadCount == 1 && HInfo->StoreCount == 1 &&
                                     B1Info->LoadCount == 1 && B1Info->StoreCount == 0 && TH != FH);
        const bool Split = SplitReadFirst || SplitStoreLoad;
        if (!InH && !InB1 && !Split) {
          continue;
        }
        if (Split) {
          const bool CondHOk = H >= BlockDeferredCondTails.size() || !BlockDeferredCondTails[H].has_value() ||
                               HInfo->LastMemIdx < BlockDeferredCondTails[H]->TriggerIdx;
          const bool CondB1Ok = H + 1 >= BlockDeferredCondTails.size() || !BlockDeferredCondTails[H + 1].has_value() ||
                                B1Info->LastMemIdx < BlockDeferredCondTails[H + 1]->TriggerIdx;
          if (CondHOk && CondB1Ok) {
            MruPlans[H] = ZeroCallMruLoopPlan {
              H, H + 1, H, HInfo->LoadIdx, false, true, B1Info->LoadIdx,
              HInfo->LoadCount == 1 && HInfo->StoreCount == 0};
            ++H; // Skip H+1 as a loop header.
          }
        } else {
          const uint32_t LoadBlk = InH ? H : (H + 1);
          const size_t LoadIdx = InH ? HInfo->LoadIdx : B1Info->LoadIdx;
          const size_t LastIdx = InH ? HInfo->LastMemIdx : B1Info->LastMemIdx;
          const bool CondOk = LoadBlk >= BlockDeferredCondTails.size() ||
                              !BlockDeferredCondTails[LoadBlk].has_value() ||
                              LastIdx < BlockDeferredCondTails[LoadBlk]->TriggerIdx;
          if (CondOk) {
            const auto& LInfo = InH ? *HInfo : *B1Info;
            MruPlans[H] = ZeroCallMruLoopPlan {
              H, H + 1, LoadBlk, LoadIdx, false, false, 0,
              LInfo.LoadCount == 1 && LInfo.StoreCount == 0};
            ++H; // Skip H+1 as a loop header.
          }
        }
      }
#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
      // Case 3 (H2-w324 opt-in): Strictly single-entry 4-block read-only diamond
      // [H, H+1, H+2, H+3] matching H2-w319 predecessor invariants:
      //   BlockPredCount[H+1]==1, [H+2]==1, [H+3]==2 (no external side entries!),
      //   StoreCount==0 on all 4 blocks, and H+1 read-only idempotent.
      if (!MruPlans.empty() && !MruPlans[H].has_value() && H + 3 < Blocks.size() &&
          HInfo->LoadCount == 0 && HInfo->StoreCount == 0 &&
          (H + 3 >= BlockDeferredSelfLoopTails.size() ||
           (!BlockDeferredSelfLoopTails[H].has_value() &&
            !BlockDeferredSelfLoopTails[H + 1].has_value() &&
            !BlockDeferredSelfLoopTails[H + 2].has_value() &&
            !BlockDeferredSelfLoopTails[H + 3].has_value())) &&
          (H + 3 >= BlockDeferredCondTails.size() ||
           (!BlockDeferredCondTails[H + 1].has_value() &&
            !BlockDeferredCondTails[H + 2].has_value() &&
            !BlockDeferredCondTails[H + 3].has_value())) &&
          TH != FH &&
          !Blocks[H + 1].Header->EntryPoint && !DispatchableBlock[H + 1] &&
          !Blocks[H + 2].Header->EntryPoint && !DispatchableBlock[H + 2] &&
          !Blocks[H + 3].Header->EntryPoint && !DispatchableBlock[H + 3] &&
          BlockPredCount[H + 1] == 1 && BlockPredCount[H + 2] == 1 && BlockPredCount[H + 3] == 2 &&
          BlockReturnTargets[H + 1].empty() && BlockReturnTargets[H + 2].empty() &&
          BlockReturnTargets[H + 3].empty() &&
          Blocks[H + 1].TermOp == IR::IROps::OP_CONDJUMP &&
          Blocks[H + 2].TermOp == IR::IROps::OP_JUMP &&
          Blocks[H + 3].TermOp == IR::IROps::OP_CONDJUMP &&
          !MatchColdRetTail(IR, Blocks[H + 1].Node).has_value() &&
          !MatchColdRetTail(IR, Blocks[H + 2].Node).has_value() &&
          !MatchColdRetTail(IR, Blocks[H + 3].Node).has_value() &&
          ((TH == static_cast<int32_t>(H + 1) && FH >= static_cast<int32_t>(H + 4)) ||
           (FH == static_cast<int32_t>(H + 1) && TH >= static_cast<int32_t>(H + 4)))) {
        const auto* J1 = IR.GetOp<IR::IROp_CondJump>(Blocks[H + 1].TermNode);
        const int32_t T1 = BlockIndexByNode.Find(J1->TrueBlock.ID().Value);
        const int32_t F1 = BlockIndexByNode.Find(J1->FalseBlock.ID().Value);
        const auto* J2 = IR.GetOp<IR::IROp_Jump>(Blocks[H + 2].TermNode);
        const int32_t T2 = BlockIndexByNode.Find(J2->TargetBlock.ID().Value);
        const auto* J3 = IR.GetOp<IR::IROp_CondJump>(Blocks[H + 3].TermNode);
        const int32_t T3 = BlockIndexByNode.Find(J3->TrueBlock.ID().Value);
        const int32_t F3 = BlockIndexByNode.Find(J3->FalseBlock.ID().Value);
        // C3-w163 / H2-w332 Gap 3: require strictly distinct conditional edges.
        const bool Edge1Ok = T1 != F1 &&
                             ((T1 == static_cast<int32_t>(H + 2) && F1 == static_cast<int32_t>(H + 3)) ||
                              (F1 == static_cast<int32_t>(H + 2) && T1 == static_cast<int32_t>(H + 3)));
        const bool Edge2Ok = (T2 == static_cast<int32_t>(H + 3));
        const bool Edge3Ok = T3 != F3 &&
                             ((T3 == static_cast<int32_t>(H) && F3 >= static_cast<int32_t>(H + 4)) ||
                              (F3 == static_cast<int32_t>(H) && T3 >= static_cast<int32_t>(H + 4)));
        if (Edge1Ok && Edge2Ok && Edge3Ok) {
          const auto B1 = MatchZeroCallMruBlock(IR, Blocks[H + 1].Node, IsRegisterOnlyOp);
          const auto B2 = MatchZeroCallMruBlock(IR, Blocks[H + 2].Node, IsRegisterOnlyOp);
          const auto B3 = MatchZeroCallMruBlock(IR, Blocks[H + 3].Node, IsRegisterOnlyOp);
          if (B1 && B2 && B3 &&
              B1->LoadCount == 1 && B1->StoreCount == 0 &&
              B2->LoadCount == 1 && B2->StoreCount == 0 &&
              B3->LoadCount == 0 && B3->StoreCount == 0 &&
              IsReadOnlyBlockIdempotent(Blocks[H + 1].Node, B1->LoadIdx)) {
            // Note: emitter integration (saving B1/B2/B3 ops + cold replay from B1->LoadIdx
            // on any read miss in H+1 or H+2) lands alongside enabling WAFEX_ENABLE_RO_DIAMOND_MRU.
            MruRoDiamondPlans[H] = ZeroCallMruRoDiamondPlan {H, H + 3, B1->LoadIdx, B2->LoadIdx};
            H += 3;
          }
        }
      }
#endif
    }
  }
  // Z3-w262: Guarantee RequiresMruSingleLoad tails only remain active on proven
  // single-load ZeroCallMru self-loops (never bypassing GuardSnapshotFaultFlags).
  for (uint32_t H = 0; H < BlockDeferredSelfLoopTails.size(); ++H) {
    if (BlockDeferredSelfLoopTails[H].has_value() &&
        BlockDeferredSelfLoopTails[H]->RequiresMruSingleLoad) {
      const bool Ok = H < MruPlans.size() && MruPlans[H].has_value() &&
                      MruPlans[H]->IsDeferredSelfLoop &&
                      MruPlans[H]->SingleMemOpInLoadBlock;
      if (!Ok) {
        BlockDeferredSelfLoopTails[H].reset();
      }
    }
  }
  std::optional<ZeroCallMruLoopPlan> ActiveMruPlan;
  uint32_t ZeroCallMruOuterLoopDepth = 0;
  uint32_t ZeroCallMruMissBreakDepth = 0;
  uint32_t ZeroCallMruB1MissBreakDepth = 0;
  uint32_t ZeroCallMruInnerLoopDepth = 0;
  uint32_t ZeroCallMruDeferExitDepth = 0;
  bool ZeroCallMruDeferHotPass = false;
  bool ZeroCallMruMissBreakEmitted = false;
  bool ZeroCallMruB1MissBreakEmitted = false;
  bool ZeroCallMruHasSnapshot = false;
  bool ZeroCallMruB1HasSnapshot = false;
  uint64_t MruB0SnapGuestRIP = 0;
  bool MruB0SnapPendingRIP = false;
  uint32_t MruB0SnapCompletedInsns = 0;
  bool MruB0SnapSeenMarker = false;
  bool MruB0SnapPendingCarryInvert = false;
  std::array<uint32_t, 64> MruB0SnapRegBaseLocals {};
  decltype(Function.SaveLocalReadAliases()) MruB0SnapReadAliases {};
  thread_local fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> MruB0SavedOps;
  thread_local fextl::vector<uint8_t> MruB0SavedDeadFlagSkip;
  thread_local fextl::vector<uint8_t> MruB1SavedDeadFlagSkip;
#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
  // C3-w163 / H2-w332 Gap 2: immutable pre-hot DeadFlagSkip snapshots for
  // diamond interior blocks H+1, H+2, H+3 (plus H2-w326 reset/restore contract).
  std::optional<ZeroCallMruRoDiamondPlan> ActiveMruRoDiamondPlan;
  thread_local fextl::vector<uint8_t> MruDiamondB1SavedDeadFlagSkip;
  thread_local fextl::vector<uint8_t> MruDiamondB2SavedDeadFlagSkip;
  thread_local fextl::vector<uint8_t> MruDiamondB3SavedDeadFlagSkip;
#endif
  thread_local fextl::vector<uint8_t> MruB0SavedDeadFlagDowngrade;
  std::optional<DeferredCondJumpTail> MruB0SavedDeferredCondTail;
  thread_local std::vector<std::optional<Wasm64::LoweringContext::ColdLoadFlagReplayState>> MruB0SavedColdLoadFlagReplays;
  thread_local std::vector<uint8_t> MruB0SavedColdEdgeReplayMasks;
  thread_local fextl::vector<int8_t> MruB0SavedElideExtLoad;
  thread_local fextl::vector<std::optional<Wasm64::LoweringContext::FusedNZCVSelectInfo>> MruB0SavedFusedNZCVSelects;
  thread_local fextl::vector<uint32_t> MruB0SavedLiveAfterGpr;
  // Z2 W556: Clear MRU snapshot buffers only if a previous or current compile activated MruPlans.
  if (__builtin_expect(Scratch.MruSavedDirty || !MruPlans.empty(), 0)) {
    if (!MruB0SavedOps.empty()) MruB0SavedOps.clear();
    if (!MruB0SavedDeadFlagSkip.empty()) MruB0SavedDeadFlagSkip.clear();
    if (!MruB1SavedDeadFlagSkip.empty()) MruB1SavedDeadFlagSkip.clear();
#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
    if (!MruDiamondB1SavedDeadFlagSkip.empty()) MruDiamondB1SavedDeadFlagSkip.clear();
    if (!MruDiamondB2SavedDeadFlagSkip.empty()) MruDiamondB2SavedDeadFlagSkip.clear();
    if (!MruDiamondB3SavedDeadFlagSkip.empty()) MruDiamondB3SavedDeadFlagSkip.clear();
#endif
    if (!MruB0SavedDeadFlagDowngrade.empty()) MruB0SavedDeadFlagDowngrade.clear();
    if (!MruB0SavedColdLoadFlagReplays.empty()) MruB0SavedColdLoadFlagReplays.clear();
    if (!MruB0SavedColdEdgeReplayMasks.empty()) MruB0SavedColdEdgeReplayMasks.clear();
    if (!MruB0SavedElideExtLoad.empty()) MruB0SavedElideExtLoad.clear();
    if (!MruB0SavedFusedNZCVSelects.empty()) MruB0SavedFusedNZCVSelects.clear();
    if (!MruB0SavedLiveAfterGpr.empty()) MruB0SavedLiveAfterGpr.clear();
    Scratch.MruSavedDirty = !MruPlans.empty();
  }
  uint32_t ActiveMruLoadBlockIndex = UINT32_MAX;
  uint64_t MruB1StartGuestRIP = 0;
  bool MruB1StartPendingRIP = false;
  uint32_t MruB1StartCompletedInsns = 0;
  bool MruB1StartSeenMarker = false;
  bool MruB1StartPendingCarryInvert = false;
  uint64_t MruB1SnapGuestRIP = 0;
  bool MruB1SnapPendingRIP = false;
  uint32_t MruB1SnapCompletedInsns = 0;
  bool MruB1SnapSeenMarker = false;
  bool MruB1SnapPendingCarryInvert = false;
  std::array<uint32_t, 64> MruB1SnapRegBaseLocals {};
  decltype(Function.SaveLocalReadAliases()) MruB1SnapReadAliases {};

  if (RegionDeferredExtRetFlagKinds == 0 && SharedSmcColdExitDepth != 0) {
    uint32_t SubAssignCount = 0;
    const DeferredSelfLoopTail* SingleSubAssign = nullptr;
    for (uint32_t BI = 0; BI < BlockDeferredSelfLoopTails.size(); ++BI) {
      const auto& Tail = BlockDeferredSelfLoopTails[BI];
      if (Tail.has_value() && Tail->IsSubAssign) {
        ++SubAssignCount;
        if (!(BI < MruPlans.size() && MruPlans[BI].has_value() && MruPlans[BI]->IsDeferredSelfLoop)) {
          SingleSubAssign = &*Tail;
        }
      }
    }
    if (SubAssignCount == 1 && SingleSubAssign != nullptr) {
      SharedSubAssignReplay.Active = true;
      SharedSubAssignReplay.DstReg = SingleSubAssign->SubAssignDstReg;
      SharedSubAssignReplay.Const = SingleSubAssign->SubAssignConst;
      SharedSubAssignReplay.CarryInvert = SingleSubAssign->SubAssignCarryInvert;
      SharedSubAssignReplay.HasPF = SingleSubAssign->SubAssignHasPF;
      SharedSubAssignReplay.HasAF = SingleSubAssign->SubAssignHasAF;
      SharedSubAssignReplay.PreserveCF = SingleSubAssign->SubAssignPreserveCF;
      SharedSubAssignReplay.Width = SingleSubAssign->SubAssignWidth;
    }
  }
  if (PhaseProf) {
    ProfT4 = PhaseProfileNowNs();
    PhaseProf->IrMruPlansNs += ProfT4 - ProfT3;
    PhaseProf->IrSetupAndScanNs += ProfT4 - ProfT0;
  }
  // Z2 W561: Hoist kSpanInvOpFlags out of the per-block loop (zero per-block guard check).
  enum SpanInvBits : uint8_t {
    kInvAll = 1u << 0,
    kInvSpecial = 1u << 1,
    kInvHasDest = 1u << 2,
  };
  static const auto kSpanInvOpFlags = []() {
    std::array<uint8_t, kTgpTableSize> T {};
    for (size_t I = 0; I < static_cast<size_t>(IR::IROps::OP_LAST) && I < kTgpTableSize; ++I) {
      const auto Op = static_cast<IR::IROps>(I);
      if (IR::GetHasDest(Op) || Op == IR::IROps::OP_STOREREGISTER) {
        T[I] |= kInvHasDest;
      }
    }
    const IR::IROps InvAllOps[] = {
      IR::IROps::OP_THUNK, IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_CALLBACKRETURN,
      IR::IROps::OP_CONTEXTCLEAR, IR::IROps::OP_JUMP, IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION,
      IR::IROps::OP_STORECONTEXTPAIR, IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_CPUID, IR::IROps::OP_MEMCPY,
      IR::IROps::OP_MEMSET, IR::IROps::OP_WASMREPMEMCPY32, IR::IROps::OP_WASMREPMEMSET32, IR::IROps::OP_THREADREMOVECODEENTRY,
    };
    for (auto Op : InvAllOps) T[static_cast<size_t>(Op)] |= kInvAll;
    const IR::IROps InvSpecOps[] = {
      IR::IROps::OP_STORECONTEXT, IR::IROps::OP_PUSHTWO, IR::IROps::OP_POP, IR::IROps::OP_POPTWO,
      IR::IROps::OP_CASPAIR, IR::IROps::OP_LOADMEMPAIR, IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_DIV,
      IR::IROps::OP_UDIV, IR::IROps::OP_XGETBV,
    };
    for (auto Op : InvSpecOps) T[static_cast<size_t>(Op)] |= kInvSpecial;
    return T;
  }();
  for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
    const uint64_t ProfBlkT0 = PhaseProf ? PhaseProfileNowNs() : 0;
    const auto& Block = Blocks[BlockIndex];
    const bool IsMruHeaderStart = !MruPlans.empty() && MruPlans[BlockIndex].has_value();
    const bool IsMruSecondBlock =
      ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->LastBlock &&
      ActiveMruPlan->LastBlock > ActiveMruPlan->HeaderBlock;
    if (UseBlockLabels) {
      if ((UseDispatchTable && !UseBlock0FastDispatch) || BlockIndex != 0) {
        Function.End(); // closes $B_H (or $to_b1 when IsMruSecondBlock, keeping unused $B_{H+1} outside $outer_hdr)
      }
    } else {
      Function.LocalGet(WasmBlockIndexLocal);
      Function.I64Const(BlockIndex);
      Function.I64Eq();
      Function.If();
    }

    if (IsMruHeaderStart) {
      ActiveMruPlan = MruPlans[BlockIndex];
      ZeroCallMruMissBreakEmitted = false;
      ZeroCallMruB1MissBreakEmitted = false;
      ZeroCallMruHasSnapshot = false;
      ZeroCallMruB1HasSnapshot = false;
      ZeroCallMruB1MissBreakDepth = 0;
      ZeroCallMruDeferExitDepth = 0;
      ZeroCallMruDeferHotPass = false;
      MruB0SavedOps.clear();
      MruB0SavedDeadFlagSkip.clear();
      MruB1SavedDeadFlagSkip.clear();
#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
      ActiveMruRoDiamondPlan.reset();
      MruDiamondB1SavedDeadFlagSkip.clear();
      MruDiamondB2SavedDeadFlagSkip.clear();
      MruDiamondB3SavedDeadFlagSkip.clear();
#endif
      MruB0SavedDeadFlagDowngrade.clear();
      MruB0SavedDeferredCondTail.reset();
      MruB0SavedColdLoadFlagReplays.clear();
      MruB0SavedColdEdgeReplayMasks.clear();
      MruB0SavedElideExtLoad.clear();
      MruB0SavedFusedNZCVSelects.clear();
      MruB0SavedLiveAfterGpr.clear();
      ActiveMruLoadBlockIndex = UINT32_MAX;
      if (ActiveMruPlan->IsDeferredSelfLoop) {
        if (BlockIndex < BlockDeferredSelfLoopTails.size() &&
            BlockDeferredSelfLoopTails[BlockIndex].has_value() &&
            BlockDeferredSelfLoopTails[BlockIndex]->IsSubAssign) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
        Require(Function.Block(), "Wasm64 H2-w295 could not open deferred MRU exit block");
        ZeroCallMruDeferExitDepth = Function.CurrentControlDepth();
        ZeroCallMruDeferHotPass = true;
      }
      const bool HoistMruActiveGuestRIP =
        ActiveMruPlan->HeaderBlock == ActiveMruPlan->LastBlock &&
        ActiveMruPlan->SingleMemOpInLoadBlock &&
        (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) &&
        !SystemImports.DirectFlatGuestMemory && !CheckTF;
      if (HoistMruActiveGuestRIP) {
        const uint64_t HdrRIP = Block.Header->EntryPoint
          ? (GuestEntry + Block.Header->GuestEntryOffset)
          : BlockOwnerRIP[BlockIndex];
        Function.I64Const(std::bit_cast<int64_t>(HdrRIP));
        Function.LocalSet(WasmActiveGuestRIPLocal);
      }
      // Z3-w269: Hoist the iter-0 ExactInsnBudgetMode check above $outer_hdr/$inner
      // on single-block deferred sub-assign MRU loops. Both hot and cold backedges
      // already subtract LoopNeed and verify `budget >= LoopNeed` before looping,
      // eliminating 6 redundant Wasm ops + 1 branch on every hop (flat1/2/3/ring16/512).
      const uint32_t MruLoopNeed = BlockGuestInsnCount[BlockIndex] > 0 ? BlockGuestInsnCount[BlockIndex] : 1u;
      const bool HoistMruIter0BudgetCheck =
        ActiveMruPlan->IsDeferredSelfLoop &&
        ZeroCallMruDeferExitDepth != 0 &&
        ActiveMruPlan->HeaderBlock == ActiveMruPlan->LastBlock &&
        ActiveMruPlan->SingleMemOpInLoadBlock &&
        BlockIndex < BlockDeferredSelfLoopTails.size() &&
        BlockDeferredSelfLoopTails[BlockIndex].has_value() &&
        BlockDeferredSelfLoopTails[BlockIndex]->IsSubAssign &&
        ExactInsnBudgetMode && !CheckTF &&
        (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) &&
        BlockGuestInsnCount[BlockIndex] > 0 &&
        (!HoistCyclicHeaderBudget || !IsBudgetHeader[BlockIndex] ||
         MaxPathFromHeader[BlockIndex] <= MruLoopNeed);
      if (HoistMruIter0BudgetCheck) {
        constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
        if (HasLocalBudget) {
          Function.LocalGet(WasmBudgetLocal);
        } else {
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load32U(BudgetOffset), "Wasm64 Z3-w269 could not load cooperative dispatch budget");
        }
        Function.I64Const(static_cast<int64_t>(MruLoopNeed));
        Function.I64LtU();
        Function.IfUnlikely();
        Function.I64Const(1);
        Function.LocalSet(WasmMemoryResultLocal);
        Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                "Wasm64 Z3-w269 hoisted iter-0 MRU budget exit");
        Function.End();
      }
      Function.Loop(); // $outer_hdr (cold re-entry after miss!)
      ZeroCallMruOuterLoopDepth = Function.CurrentControlDepth();
      if (ActiveMruPlan->IsSplit) {
        Require(Function.Block(), "Wasm64 H2-w302 could not open split MRU B1 miss block");
        ZeroCallMruB1MissBreakDepth = Function.CurrentControlDepth();
      }
      Require(Function.Block(), "Wasm64 H2-w295 could not open MRU miss block");
      ZeroCallMruMissBreakDepth = Function.CurrentControlDepth();
      Function.Loop(); // $inner (0-call hot loop!)
      ZeroCallMruInnerLoopDepth = Function.CurrentControlDepth();
      if (ActiveMruPlan->LastBlock > ActiveMruPlan->HeaderBlock) {
        Require(Function.Block(), "Wasm64 H2-w295 could not open MRU inner B1 block");
      }
    }

    // An interior self-loop in the indexed layout still needs its own loop.
    // The direct layout already has a label for its only possible backedge.
    const bool SuppressSelfLoop =
      ActiveMruPlan.has_value() && ActiveMruPlan->HeaderBlock == BlockIndex &&
      ActiveMruPlan->LastBlock == BlockIndex;
    const auto* SelfLoopBranch = (UseDispatchTable && !SuppressSelfLoop) ? Block.SelfLoopBranch : nullptr;
    std::optional<DeferredSelfLoopTail> DeferredTail =
      (BlockIndex < BlockDeferredSelfLoopTails.size()) ? std::move(BlockDeferredSelfLoopTails[BlockIndex]) : std::nullopt;
    std::optional<DeferredCondJumpTail> DeferredCondTail =
      (BlockIndex < BlockDeferredCondTails.size()) ? std::move(BlockDeferredCondTails[BlockIndex]) : std::nullopt;
    std::optional<DeferredReturnFlagsPlan> DeferredReturnFlags;
    if (!CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit && !FlagsLiveIn.empty() &&
        !DeferredTail && !DeferredCondTail && !SelfLoopBranch &&
        !BlockReturnTargets[BlockIndex].empty() && InternalExitTarget[BlockIndex] < 0) {
      DeferredReturnFlags = MatchDeferredReturnFlags(IR, Block.Node, BlockReturnTargets[BlockIndex],
                                                     FlagsLiveIn, GuestEntry);
    }
    std::optional<ColdRetTailPlan> ColdRetTail;
    if (HasExplicitLoopBackEdge && Blocks.size() > 1 && !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
        FastMem.HoistTracker == nullptr && SystemImports.MemoryLoad.has_value() && HasHoistedPageCache &&
        !SystemImports.DirectFlatGuestMemory && FastMem.HoistTracker == nullptr &&
        !HasDeferredSyscallR11 && RegionDeferredExtRetFlagKinds == 0 &&
        !DeferredTail && !DeferredCondTail && !SelfLoopBranch && !DeferredReturnFlags.has_value() &&
        BlockReturnTargets[BlockIndex].empty() && EntryPointTargets.size() == 1) {
      ColdRetTail = MatchColdRetTail(IR, Block.Node);
    }
    if (SelfLoopBranch && !DeferredTail) {
      Function.Loop();
    }
    static const BlockIndexMap DummyBlockIndexMap;
    LoweringContext Context {Function, IR, GuestEntry, ThunkImport, DummyBlockIndexMap};
    Context.SpillLocals = &SpillLocals;
    Context.SHA256LocalBase = SHA256LocalBase;
    Context.SystemImports = &SystemImports;
    Context.RegionDeferredExtRetFlagKinds = RegionDeferredExtRetFlagKinds;
    Context.CurrentGuestRIP = Block.Header->EntryPoint
      ? (GuestEntry + Block.Header->GuestEntryOffset)
      : ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Block.Header->GuestEntryOffset));
#if defined(WAFEX_SNAPSHOT_COMPILER)
    struct ScopedRepEntryFlagsReset {
      ~ScopedRepEntryFlagsReset() noexcept { Wasm64::SetActiveRepEntryFlagsBase(0u); }
    } RepBlockGuard;
    if (RepEntryFlagsBase != 0u && snapshot_is_rep_cmps_scas_at(BlockOwnerRIP[BlockIndex])) {
      Wasm64::SetActiveRepEntryFlagsBase(RepEntryFlagsBase);
    } else {
      Wasm64::SetActiveRepEntryFlagsBase(0u);
    }
#endif
    Context.SharedColdExitDepth = SharedColdExitDepth;
    Context.SharedSmcColdExitDepth = SharedSmcColdExitDepth;
    Context.SharedInvalidateExitDepth = SharedInvalidateExitDepth;
    Context.SharedTailExitDepth = SharedTailExitDepth;
    Context.DispatchLoopDepth = DispatchLoopDepth;
    if (UseBlockLabels && !SelfLoopBranch && !DeferredTail) {
      Context.NextBlockIndex = BlockIndex + 1;
    }
    Context.LoopStartsAtEntry = LoopStartsAtEntry || SingleLoopHeaderMultiEntry;
    Context.GuestAddressSize = GuestAddressSize;
    Context.WritesCsIdx = WritesCsIdx;
    Context.UsedRegisters = UsedRegisters;
    Context.DirtyRegisters = DirtyRegisters;
    Context.ExitDirtyRegisters = ReachDirtyRegisters[BlockIndex];
    Context.ExternalExitFunctionCount = ExternalExitFunctionCount;
    Context.ImportTracker = &ImportTracker;
    Context.FastMem = &FastMem;
    Context.PrivateGlobalMIC = ActivePrivateGlobalMIC;
    Context.ReadOnlyMemory = ReadOnlyMemory;
    Context.ExtraCodePages = &ExtraCodePages;
    Context.EntryPointTargets = &EntryPointTargets;
    Context.ReturnTargets = &BlockReturnTargets[BlockIndex];
    Context.CheckTF = CheckTF;
    Context.SelfReturnCallRelocs = &SelfReturnCallRelocs;
    Context.HasHoistedPageCache = HasHoistedPageCache;
    Context.HasHoistedSysFlags = HasHoistedSysFlags;
    Context.HasHoistedStackPage = HasHoistedStackPage;
    Context.StackBaseLocal = StackBaseLocal;
    Context.HasMruPageCache = HasMruPageCache && BlockInLoop[BlockIndex];
    Context.HasDualWriteMru = HasDualWriteMru && Context.HasMruPageCache;
    Context.HasMultiPageBucketMru = HasMultiPageBucketMru && Context.HasMruPageCache;
    Context.HasQuadReadMru = HasQuadReadMru && Context.HasMruPageCache && !Context.HasMultiPageBucketMru;
    Context.QuadReadMruBases = QuadReadMruBases;
    if (Context.HasMruPageCache && !HasMultiPageBucketMru && LoopStoreBaseCount > 0) {
      Context.BlockStoreBaseLocals = LoopStoreBaseLocals;
      Context.BlockStoreBaseCount = LoopStoreBaseCount;
      Context.BlockWriteSlot1Locals = LoopWriteSlot1Locals;
      Context.BlockWriteSlot1Count = LoopWriteSlot1Count;
      Context.RegBaseLocals.fill(UINT32_MAX);
    } else if (Context.HasMruPageCache || Context.HasHoistedStackPage) {
      AnalyzeBlockMruHints(BlockIndex,
                           Context.BlockStoreBaseLocals, Context.BlockStoreBaseCount,
                           Context.BlockWriteSlot1Locals, Context.BlockWriteSlot1Count);
      Context.RegBaseLocals.fill(UINT32_MAX);
    } else {
      Context.ResetBlockMruHints();
    }
    Context.HasLastSnapshotLocation = false;
    Context.HasLocalBudget = HasLocalBudget;
    Context.ExactInsnBudgetMode = ExactInsnBudgetMode;
    Context.CurrentBlockGuestInsns = BlockGuestInsnCount[BlockIndex];
    Context.CurrentBlockCompletedInsns = 0;
    Context.CurrentBlockSeenMarker = false;
    Context.PendingCarryInvert = false;
    Context.HasHoistedFastSyscall = HasHoistedFastSyscall;
    Context.HasDeferredSyscallR11 = HasDeferredSyscallR11;
    Context.HasHoistedDefaultMxcsr = HasHoistedDefaultMxcsr;
    Context.FlushedF32XmmMask = 0;
    Context.ForcedMxcsrRunMode = 0;
    Context.CachedPageBaseRaw = 0;
    Context.CachedPageBaseValid = false;
    Context.CacheExtGPR = CacheExtGPR;
    Context.CacheExtVec = CacheExtVec;
    const uint64_t LoopHeaderRIP = Context.CurrentGuestRIP;
    uint32_t SelfLoopDepth = 0;
    bool DeferredLoopClosed = false;
    auto EmitDeferredSelfLoopExitEpilogue = [&]() {
      if (Context.PendingGuestRIP) {
        Context.EmitPendingGuestRIP();
        Context.PendingGuestRIP = false;
      }
    auto EmitDeferredFlags = [&]() {
      if (DeferredTail->IsSubAssign) {
        EmitSubAssignFlagsReplay(
          Function, LocalForRegister(DeferredTail->SubAssignDstReg),
          DeferredTail->SubAssignConst, DeferredTail->SubAssignWidth,
          DeferredTail->SubAssignHasPF, DeferredTail->SubAssignHasAF,
          DeferredTail->SubAssignPreserveCF, DeferredTail->SubAssignCarryInvert);
        return;
      }
      for (const auto& [ReplayNode, ReplayOp] : DeferredTail->ReplayNodes) {
        switch (ReplayOp->Op) {
        case IR::IROps::OP_XOR: Context.Op_Bitwise(ReplayNode, ReplayOp); break;
        case IR::IROps::OP_NOT: Context.Op_Not(ReplayNode, ReplayOp); break;
        case IR::IROps::OP_STOREAF:
        case IR::IROps::OP_STOREPF: Context.Op_StoreFlag(ReplayNode, ReplayOp); break;
        case IR::IROps::OP_SUB: Context.Op_Sub(ReplayNode, ReplayOp); break;
        case IR::IROps::OP_SUBWITHFLAGS:
        case IR::IROps::OP_SUBNZCV: Context.Op_AddSubFlags(ReplayNode, ReplayOp); break;
        case IR::IROps::OP_CARRYINVERT: Context.Op_CarryArithmetic(ReplayNode, ReplayOp); break;
        default: Require(false, "Wasm64 unexpected deferred self-loop replay op {}", IR::GetName(ReplayOp->Op));
        }
      }
    };
      if (DeferredTail->IsSubAssign && DeferredTail->RequiresMruSingleLoad) {
        // Z3-w262: On iteration-0 budget exit (kind == 0), preserve incoming flags verbatim.
        Function.LocalGet(WasmDeferredRetKindLocal);
        Function.I64Eqz();
        Function.I32Eqz();
        Function.If();
        EmitDeferredFlags();
        Function.End();
      } else {
        EmitDeferredFlags();
      }
      if (DeferredTail->IsSubAssign && (SharedSubAssignReplay.Active || DeferredTail->RequiresMruSingleLoad)) {
        Function.I64Const(0);
        Function.LocalSet(WasmDeferredRetKindLocal);
      }
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
      Function.LocalSet(WasmActiveGuestRIPLocal);
      if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
        if (HasLocalBudget) {
          EmitFlushLocalBudget(Function);
        }
        EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
        Function.LocalGet(WasmStateParameter);
        Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
        constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
        Require(Function.I64Store(RIPOffset, 3), "Wasm64 could not store self-loop dispatch-budget guest RIP");
        Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
        Function.Return();
      }
      Function.End();
      Context.SawTerminator = true;
    };
    const bool EntryCheckedInPrologue =
      ExactInsnBudgetMode && GuestEntries.size() == 1 &&
      BlockIndex == EntryBlockIndex && !HasSingleEntryLoopCheck;
    const bool ElidedByAcyclicHoist =
      (HoistAcyclicMaxPathBudget && !NeedsLoopBudgetCheck[BlockIndex]) ||
      (HoistCyclicHeaderBudget && !IsBudgetHeader[BlockIndex]);
    auto EmitBudgetCheckWithHoist = [&](uint64_t CheckRIP) {
      const uint32_t SavedBBInsns = Context.CurrentBlockGuestInsns;
      if (HoistCyclicHeaderBudget && IsBudgetHeader[BlockIndex] &&
          MaxPathFromHeader[BlockIndex] > SavedBBInsns) {
        Context.CurrentBlockGuestInsns = MaxPathFromHeader[BlockIndex];
      }
      EmitDispatchBudgetCheck(Context, CheckRIP);
      Context.CurrentBlockGuestInsns = SavedBBInsns;
    };
    // H2-w295: Route Blocks [H..E] inside the zero-call inner loop.
    if (ActiveMruPlan.has_value() && BlockIndex >= ActiveMruPlan->HeaderBlock &&
        BlockIndex <= ActiveMruPlan->LastBlock) {
      const uint32_t ExtraOuterUnused = (ActiveMruPlan->LastBlock > ActiveMruPlan->HeaderBlock) ? 1u : 0u;
      Context.DispatchLoopDepth = ZeroCallMruInnerLoopDepth;
      const uint32_t SplitExtra = ActiveMruPlan->IsSplit ? 1u : 0u;
      Context.MruMissExtraDepth = 3u + ExtraOuterUnused + SplitExtra;
      Context.MruInnerLoopHeaderBlock = ActiveMruPlan->HeaderBlock;
      Context.MruInnerLoopLastBlock = ActiveMruPlan->LastBlock;
      if (BlockIndex == ActiveMruPlan->LoadBlock) {
        Context.MruMissBreakDepth = ZeroCallMruMissBreakDepth;
        Context.MruMissBreakEmitted = &ZeroCallMruMissBreakEmitted;
      } else if (ActiveMruPlan->IsSplit && BlockIndex == ActiveMruPlan->LastBlock) {
        Context.MruMissBreakDepth = ZeroCallMruB1MissBreakDepth;
        Context.MruMissBreakEmitted = &ZeroCallMruB1MissBreakEmitted;
      }
      if (IsMruSecondBlock) {
        MruB1StartGuestRIP = Context.CurrentGuestRIP;
        MruB1StartPendingRIP = Context.PendingGuestRIP;
        MruB1StartCompletedInsns = Context.CurrentBlockCompletedInsns;
        MruB1StartSeenMarker = Context.CurrentBlockSeenMarker;
        MruB1StartPendingCarryInvert = Context.PendingCarryInvert;
      }
    }
    if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
      if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
        Context.PendingGuestRIP = true;
      } else if (!(ActiveMruPlan.has_value() &&
                   ActiveMruPlan->HeaderBlock == ActiveMruPlan->LastBlock &&
                   ActiveMruPlan->SingleMemOpInLoadBlock &&
                   BlockIndex == ActiveMruPlan->HeaderBlock && !CheckTF)) {
        Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
        Function.LocalSet(WasmActiveGuestRIPLocal);
      }
      if (NeedsLoopBudgetCheck[BlockIndex] ||
          (ExactInsnBudgetMode && !CheckTF &&
           (BlockGuestInsnCount[BlockIndex] > 0 ||
            (HoistCyclicHeaderBudget && IsBudgetHeader[BlockIndex] && MaxPathFromHeader[BlockIndex] > 0)) &&
           !EntryCheckedInPrologue && !ElidedByAcyclicHoist)) {
        // H1-w239a: In ExactInsnBudgetMode every BB with >0 guest instructions
        // MUST verify budget >= CurrentBlockGuestInsns before executing so
        // EmitChargeCurrentBlockBudget can never underflow uint32_t budget.
        // Z3-w264: On a hoisted single-load deferred sub-assign MRU loop, route
        // header budget exhaustion through ZeroCallMruDeferExitDepth so:
        //   (1) no redundant RIP store is emitted inside $inner, and
        //   (2) iteration k>=1 exits replay deferred flags (iter-0 preserves incoming flags).
        if (ZeroCallMruDeferHotPass && ZeroCallMruDeferExitDepth != 0 &&
            DeferredTail.has_value() && DeferredTail->IsSubAssign &&
            ExactInsnBudgetMode && !CheckTF &&
            ActiveMruPlan.has_value() &&
            ActiveMruPlan->HeaderBlock == ActiveMruPlan->LastBlock &&
            ActiveMruPlan->SingleMemOpInLoadBlock &&
            BlockIndex == ActiveMruPlan->HeaderBlock) {
          const uint32_t MruLoopNeed = BlockGuestInsnCount[BlockIndex] > 0 ? BlockGuestInsnCount[BlockIndex] : 1u;
          const bool AlreadyHoistedIter0Budget =
            BlockGuestInsnCount[BlockIndex] > 0 &&
            (!HoistCyclicHeaderBudget || !IsBudgetHeader[BlockIndex] ||
             MaxPathFromHeader[BlockIndex] <= MruLoopNeed);
          if (!AlreadyHoistedIter0Budget) {
            uint32_t Required = Context.CurrentBlockGuestInsns;
            if (HoistCyclicHeaderBudget && IsBudgetHeader[BlockIndex] &&
                MaxPathFromHeader[BlockIndex] > Required) {
              Required = MaxPathFromHeader[BlockIndex];
            }
            constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
            if (Context.HasLocalBudget) {
              Function.LocalGet(WasmBudgetLocal);
            } else {
              Function.LocalGet(WasmStateParameter);
              Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget");
            }
            Function.I64Const(static_cast<int64_t>(Required));
            Function.I64LtU();
            Function.IfUnlikely();
            Function.I64Const(1);
            Function.LocalSet(WasmMemoryResultLocal);
            Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                    "Wasm64 Z3-w264 deferred MRU header budget exit");
            Function.End();
          }
        } else {
          EmitBudgetCheckWithHoist(Context.CurrentGuestRIP);
        }
      }
    } else if (!CheckTF) {
      const uint64_t InternalRestartRIP =
        BlockFirstMarkerRIP[BlockIndex] != 0 ? BlockFirstMarkerRIP[BlockIndex] : BlockOwnerRIP[BlockIndex];
      if (InternalRestartRIP != 0 &&
          (NeedsLoopBudgetCheck[BlockIndex] ||
           (ExactInsnBudgetMode &&
            (BlockGuestInsnCount[BlockIndex] > 0 ||
             (HoistCyclicHeaderBudget && IsBudgetHeader[BlockIndex] && MaxPathFromHeader[BlockIndex] > 0)) &&
            !ElidedByAcyclicHoist))) {
        // Internal back-edge targets (REP loops) and non-loop multi-BB
        // interiors in ExactInsnBudgetMode must verify budget before executing
        // (and before charging exact CurrentBlockGuestInsns at BB exit).
        EmitBudgetCheckWithHoist(InternalRestartRIP);
      }
    }
    if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
      if (DeferredTail && DeferredTail->IsSubAssign &&
          RegionDeferredExtRetFlagKinds != 0) {
        DeferredTail.reset();
      }
      if (DeferredTail) {
        if (DeferredTail->IsSubAssign &&
            !(ActiveMruPlan.has_value() && ActiveMruPlan->IsDeferredSelfLoop)) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
        if (ActiveMruPlan.has_value() && ActiveMruPlan->IsDeferredSelfLoop) {
          SelfLoopDepth = ZeroCallMruInnerLoopDepth;
        } else {
          Function.Loop();
          SelfLoopDepth = Function.CurrentControlDepth();
        }
        if (!DeferredTail->FirstOpIsGuestOpcode) {
          if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
            Context.CurrentGuestRIP = LoopHeaderRIP;
            Context.PendingGuestRIP = true;
          } else if (!(ActiveMruPlan.has_value() &&
                       ActiveMruPlan->HeaderBlock == ActiveMruPlan->LastBlock &&
                       ActiveMruPlan->SingleMemOpInLoadBlock &&
                       BlockIndex == ActiveMruPlan->HeaderBlock && !CheckTF)) {
            Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
            Function.LocalSet(WasmActiveGuestRIPLocal);
          }
        }
      }
      if (CheckTF && Block.Header->EntryPoint) {
        EmitSingleStepEntryCheck(Context);
      }
      if (Block.SelfLoopBranch && !CheckTF) {
        if (GuestAddressSize == IR::OpSize::i32Bit) {
          EmitScalarLoopPrefix(Context, Block.Node);
        } else if (GuestAddressSize == IR::OpSize::i64Bit && Context.FastMem && Context.HasHoistedPageCache) {
          EmitByteSumLoopPrefix(Context, Block.Node);
          EmitArm64CopyLoopPrefix(Context, Block.Node);
          EmitArm64FillLoopPrefix(Context, Block.Node);
          EmitDualStreamVectorCopyLoopPrefix(Context, Block.Node);
          EmitVectorFillBurstLoopPrefix(Context, Block.Node);
#ifdef WAFEX_ENABLE_VEC_ARITH_BURST
          EmitVectorArithBurstLoopPrefix(Context, Block.Node);
#endif
        }
      }
    }
    Context.BlockBodyDepth = Function.CurrentControlDepth();
    if (HasDeferredSyscallR11 && BlockReadsIncomingR11[BlockIndex]) {
      EmitFlushDeferredSyscallR11(Function, &FastMem);
    }
    std::optional<size_t> DeferredSyscallRipStoreIdx;
    auto& DeadFlagSkip = Scratch.DeadFlagSkip;
    thread_local std::vector<std::optional<Wasm64::LoweringContext::ColdLoadFlagReplayState>> ColdLoadFlagReplays;
    thread_local std::vector<uint8_t> ColdEdgeReplayMasks;
    // Z2 W570: Guard clear() on empty scratch vectors (avoids redundant calls on every block).
    if (!ColdLoadFlagReplays.empty()) ColdLoadFlagReplays.clear();
    if (!ColdEdgeReplayMasks.empty()) ColdEdgeReplayMasks.clear();
    auto& DeadFlagDowngrade = Scratch.DeadFlagDowngrade;
    if (!DeadFlagSkip.empty()) DeadFlagSkip.clear();
    if (!DeadFlagDowngrade.empty()) DeadFlagDowngrade.clear();
    auto& IsRmwPairedLoad = Scratch.IsRmwPairedLoad;
    thread_local fextl::vector<uint8_t> IsRmwPairedStore;
    if (!IsRmwPairedLoad.empty()) IsRmwPairedLoad.clear();
    if (!IsRmwPairedStore.empty()) IsRmwPairedStore.clear();
#if defined(WAFEX_SNAPSHOT_COMPILER)
    // H1-w239b: Pre-scan each guest instruction in this block for split
    // multi-store sequences sharing a base address (256-bit VMOVDQU/VMOVUPS
    // and FXSAVE). Before the first store commits, emit a fast page-crossing
    // guard calling StoreSlow(start, 0, state, spanWidth) so P0(RW)/P1(RO)
    // faults cleanly with zero torn bytes.
    auto& SplitStoreProbes = Scratch.SplitStoreProbes;
    SplitStoreProbes.clear();
    if (BlockStoreOpCount[BlockIndex] >= 2 && !SystemImports.DirectFlatGuestMemory && SystemImports.MemoryStore.has_value() &&
        !isolated_rmw() && !isolated_split_store()) {
      auto ConstOffsetBytes = [&](IR::OrderedNodeWrapper Off, IR::MemOffsetType Ty, uint8_t Scale,
                                  int64_t& Out) -> bool {
        if (Off.IsInvalid()) {
          Out = 0;
          return true;
        }
        uint64_t Raw = 0;
        if (!Context.TryResolveConstantValue(Off, Raw)) {
          return false;
        }
        int64_t Ext = 0;
        switch (Ty) {
        case IR::MemOffsetType::SXTX: Ext = std::bit_cast<int64_t>(Raw); break;
        case IR::MemOffsetType::UXTW: Ext = static_cast<int64_t>(static_cast<uint32_t>(Raw)); break;
        case IR::MemOffsetType::SXTW: Ext = static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(Raw))); break;
        default: return false;
        }
        Out = Ext * static_cast<int64_t>(Scale);
        return true;
      };
      auto StoreSizeBytes = [](IR::OpSize Sz) -> uint32_t {
        switch (Sz) {
        case IR::OpSize::i8Bit: return 1;
        case IR::OpSize::i16Bit: return 2;
        case IR::OpSize::i32Bit: return 4;
        case IR::OpSize::i64Bit: return 8;
        case IR::OpSize::i128Bit: return 16;
        default: return 0;
        }
      };
      auto& Groups = Scratch.SplitStoreGroups;
      Groups.clear();
      auto FlushGroups = [&]() {
        for (const auto& G : Groups) {
          if (G.Count >= 2 && G.MaxEnd > G.MinOff) {
            const int64_t Span = G.MaxEnd - G.MinOff;
            if (Span > 8 && Span <= 1024) {
              SplitStoreProbes.push_back({G.FirstStore, G.Base, G.MinOff, static_cast<uint32_t>(Span)});
            }
          }
        }
        Groups.clear();
      };
      for (auto [ScanNode, ScanOp] : BlockFullOps(BlockIndex)) {
        if (ScanOp->Op == IR::IROps::OP_GUESTOPCODE) {
          FlushGroups();
          continue;
        }
        IR::OrderedNodeWrapper BaseWrap {};
        int64_t OffBytes = 0;
        uint32_t Bytes = 0;
        if (ScanOp->Op == IR::IROps::OP_STOREMEM) {
          const auto* St = IR.GetOp<IR::IROp_StoreMem>(ScanNode);
          if ((St->Class != IR::RegClass::GPR && St->Class != IR::RegClass::FPR) || St->Addr.IsInvalid()) {
            continue;
          }
          Bytes = StoreSizeBytes(ScanOp->Size);
          if (Bytes == 0 || !ConstOffsetBytes(St->Offset, St->OffsetType, St->OffsetScale, OffBytes)) {
            continue;
          }
          BaseWrap = St->Addr;
        } else if (ScanOp->Op == IR::IROps::OP_STOREMEMPAIR) {
          const auto* Pair = IR.GetOp<IR::IROp_StoreMemPair>(ScanNode);
          if ((Pair->Class != IR::RegClass::GPR && Pair->Class != IR::RegClass::FPR) || Pair->Addr.IsInvalid()) {
            continue;
          }
          const uint32_t ElemBytes = StoreSizeBytes(ScanOp->Size);
          if (ElemBytes == 0) {
            continue;
          }
          Bytes = ElemBytes * 2u;
          OffBytes = static_cast<int64_t>(static_cast<int32_t>(Pair->Offset));
          BaseWrap = Pair->Addr;
        } else {
          continue;
        }
        // Unwrap simple Add(base, const) / Copy(base) so split stores match.
        for (int Step = 0; Step < 2 && !BaseWrap.IsImmediate(); ++Step) {
          const auto* BH = IR.GetOp<IR::IROp_Header>(BaseWrap);
          if (BH->Op == IR::IROps::OP_COPY) {
            BaseWrap = IR.GetOp<IR::IROp_Copy>(BaseWrap)->Source;
          } else if (BH->Op == IR::IROps::OP_ADD && BH->Size == IR::OpSize::i64Bit) {
            const auto* Add = IR.GetOp<IR::IROp_Add>(BaseWrap);
            uint64_t AddC = 0;
            if (Context.TryResolveConstantValue(Add->Src2, AddC)) {
              OffBytes += std::bit_cast<int64_t>(AddC);
              BaseWrap = Add->Src1;
            } else {
              break;
            }
          } else {
            break;
          }
        }
        if (BaseWrap.IsInvalid()) {
          continue;
        }
        const IR::NodeID BaseID = BaseWrap.ID();
        const int64_t EndBytes = OffBytes + static_cast<int64_t>(Bytes);
        bool Found = false;
        for (auto& G : Groups) {
          if (G.BaseID == BaseID) {
            if (OffBytes < G.MinOff) G.MinOff = OffBytes;
            if (EndBytes > G.MaxEnd) G.MaxEnd = EndBytes;
            ++G.Count;
            Found = true;
            break;
          }
        }
        if (!Found) {
          Groups.push_back({BaseID, BaseWrap, ScanNode, OffBytes, EndBytes, 1});
        }
      }
      FlushGroups();
    }
    // H2-w229: Pre-scan each guest instruction for masked vector loads/stores
    // (VMASKMOVPS/PD, VPMASKMOVD/Q, 128-bit and paired 256-bit halves).
    // - Stores: emit a single zero-write cross-page pre-probe covering all active
    //   lanes (across both halves for 256-bit) before any lane store commits.
    // - Paired 256-bit loads: stage the low 128-bit result in WasmSecondaryVectorLocal
    //   and commit it only after the high half completes without faulting.
    auto& MaskedStorePairs = Scratch.MaskedStorePairs;
    MaskedStorePairs.clear();
    auto& MaskedStorePairedHighs = Scratch.MaskedStorePairedHighs;
    MaskedStorePairedHighs.clear();
    auto& MaskedLoadPairs = Scratch.MaskedLoadPairs;
    MaskedLoadPairs.clear();
    const bool EnableMaskedStorePreProbe =
      !SystemImports.DirectFlatGuestMemory && SystemImports.MemoryStore.has_value();
    if (BlockHasMaskedVecOp[BlockIndex]) {
      auto IsMaskedLoadOp = [](IR::IROps Op) noexcept {
        return Op == IR::IROps::OP_VLOADVECTORMASKED || Op == IR::IROps::OP_WASMLOADVECTORMASKED;
      };
      auto IsSafeBetweenStorePair = [](IR::IROps Op) noexcept {
        return Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
               Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
               Op == IR::IROps::OP_ENDBLOCK;
      };
      auto IsSafeBetweenLoadPair = [](IR::IROps Op) noexcept {
        return Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
               Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
               Op == IR::IROps::OP_ENDBLOCK || Op == IR::IROps::OP_COPY ||
               Op == IR::IROps::OP_VMOV || Op == IR::IROps::OP_LOADREGISTER ||
               Op == IR::IROps::OP_LOADCONTEXT;
      };
      auto MatchesNode = [](IR::OrderedNodeWrapper W, IR::NodeID ID) noexcept {
        return !W.IsInvalid() && !W.IsImmediate() && W.ID() == ID;
      };
      auto MatchesAnyID = [&](IR::OrderedNodeWrapper W, const fextl::vector<IR::NodeID>& IDs) noexcept {
        if (W.IsInvalid() || W.IsImmediate()) {
          return false;
        }
        const IR::NodeID WID = W.ID();
        for (const IR::NodeID ID : IDs) {
          if (WID == ID) {
            return true;
          }
        }
        return false;
      };

      bool HasPendingStore = false;
      IR::Ref PendingStoreNode {};
      bool PendingStorePairSafe = false;
      auto& StoreInterveningDefs = Scratch.StoreInterveningDefs;
      StoreInterveningDefs.clear();

      bool HasPendingLoad = false;
      IR::Ref PendingLoadNode {};
      IR::NodeID PendingLoadID {};
      uint8_t PendingLoadRegRaw = 0;
      bool PendingLoadPairSafe = false;

      auto ResetMaskedWindow = [&]() {
        HasPendingStore = false;
        PendingStorePairSafe = false;
        StoreInterveningDefs.clear();
        HasPendingLoad = false;
        PendingLoadPairSafe = false;
      };

      for (auto [ScanNode, ScanOp] : BlockFullOps(BlockIndex)) {
        if (ScanOp->Op == IR::IROps::OP_GUESTOPCODE) {
          ResetMaskedWindow();
          continue;
        }
        if (ScanOp->Op == IR::IROps::OP_VSTOREVECTORMASKED) {
          if (EnableMaskedStorePreProbe) {
            if (!HasPendingStore) {
              HasPendingStore = true;
              PendingStoreNode = ScanNode;
              PendingStorePairSafe = true;
              StoreInterveningDefs.clear();
            } else if (PendingStorePairSafe) {
              const auto* HighSt = IR.GetOp<IR::IROp_VStoreVectorMasked>(ScanNode);
              const bool OperandsReady =
                HighSt != nullptr &&
                !MatchesAnyID(HighSt->Mask, StoreInterveningDefs) &&
                !MatchesAnyID(HighSt->Addr, StoreInterveningDefs) &&
                !MatchesAnyID(HighSt->Offset, StoreInterveningDefs);
              if (OperandsReady) {
                MaskedStorePairs.push_back({PendingStoreNode, ScanNode, ScanOp});
                MaskedStorePairedHighs.push_back(ScanNode);
              }
              HasPendingStore = false;
              PendingStorePairSafe = false;
              StoreInterveningDefs.clear();
            } else {
              HasPendingStore = true;
              PendingStoreNode = ScanNode;
              PendingStorePairSafe = true;
              StoreInterveningDefs.clear();
            }
          }
          if (HasPendingLoad) {
            PendingLoadPairSafe = false;
          }
          continue;
        }
        if (IsMaskedLoadOp(ScanOp->Op)) {
          if (!HasPendingLoad) {
            const IR::PhysicalRegister LowReg {ScanNode};
            HasPendingLoad = true;
            PendingLoadNode = ScanNode;
            PendingLoadID = IR.WrapNode(ScanNode).ID();
            PendingLoadRegRaw = LowReg.Raw;
            PendingLoadPairSafe = !LowReg.IsInvalid();
          } else if (PendingLoadPairSafe) {
            IR::OrderedNodeWrapper HighMask {}, HighAddr {}, HighOffset {};
            if (ScanOp->Op == IR::IROps::OP_VLOADVECTORMASKED) {
              const auto* HighLd = IR.GetOp<IR::IROp_VLoadVectorMasked>(ScanNode);
              HighMask = HighLd->Mask;
              HighAddr = HighLd->Addr;
              HighOffset = HighLd->Offset;
            } else {
              const auto* HighLd = IR.GetOp<IR::IROp_WasmLoadVectorMasked>(ScanNode);
              HighMask = HighLd->Mask;
              HighAddr = HighLd->Addr;
              HighOffset = HighLd->Offset;
            }
            const IR::PhysicalRegister HighReg {ScanNode};
            const bool DistinctDst = !HighReg.IsInvalid() && HighReg.Raw != PendingLoadRegRaw;
            const bool HighReadsLow =
              MatchesNode(HighMask, PendingLoadID) ||
              MatchesNode(HighAddr, PendingLoadID) ||
              MatchesNode(HighOffset, PendingLoadID);
            if (DistinctDst && !HighReadsLow) {
              MaskedLoadPairs.push_back({PendingLoadNode, ScanNode});
            }
            HasPendingLoad = false;
            PendingLoadPairSafe = false;
          } else {
            const IR::PhysicalRegister LowReg {ScanNode};
            HasPendingLoad = true;
            PendingLoadNode = ScanNode;
            PendingLoadID = IR.WrapNode(ScanNode).ID();
            PendingLoadRegRaw = LowReg.Raw;
            PendingLoadPairSafe = !LowReg.IsInvalid();
          }
          if (HasPendingStore) {
            PendingStorePairSafe = false;
          }
          continue;
        }
        if (HasPendingStore && PendingStorePairSafe) {
          if (!IsSafeBetweenStorePair(ScanOp->Op)) {
            PendingStorePairSafe = false;
          } else if (ScanOp->Op != IR::IROps::OP_INLINECONSTANT && ScanOp->Op != IR::IROps::OP_CONSTANT) {
            StoreInterveningDefs.push_back(IR.WrapNode(ScanNode).ID());
          }
        }
        if (HasPendingLoad && PendingLoadPairSafe) {
          if (!IsSafeBetweenLoadPair(ScanOp->Op)) {
            PendingLoadPairSafe = false;
          } else {
            // Abort pairing if an intervening op overwrites the low destination register.
            const IR::PhysicalRegister MidReg {ScanNode};
            if (!MidReg.IsInvalid() && MidReg.Raw == PendingLoadRegRaw) {
              PendingLoadPairSafe = false;
            } else if (ScanOp->Op == IR::IROps::OP_COPY && MatchesNode(IR.GetOp<IR::IROp_Copy>(ScanNode)->Source, PendingLoadID)) {
              PendingLoadPairSafe = false;
            } else if (ScanOp->Op == IR::IROps::OP_VMOV && MatchesNode(IR.GetOp<IR::IROp_VMov>(ScanNode)->Source, PendingLoadID)) {
              PendingLoadPairSafe = false;
            }
          }
        }
      }
    }
    IR::Ref PendingMaskedLoadHighNode {};
#endif
    std::optional<uint32_t> PendingMaskedLoadDstLocal;
    auto& FusedNZCVSelects = Scratch.FusedNZCVSelects;
    if (!FusedNZCVSelects.empty()) FusedNZCVSelects.clear();
    if (!CheckTF) {
      const auto BlockOps = BlockTermOps(BlockIndex);
      if (HasHoistedFastSyscall && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
          BlockOps.size() >= 2 && BlockOps.back().second->Op == IR::IROps::OP_WASMSYSCALL &&
          IR.GetOp<IR::IROp_WasmSyscall>(BlockOps.back().first)->IsSyscallInst) {
        auto IsIgnorableMetaOp = [](IR::IROps Op) noexcept {
          return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INLINECONSTANT ||
                 Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET || Op == IR::IROps::OP_INVALIDATEFLAGS ||
                 Op == IR::IROps::OP_BEGINBLOCK || Op == IR::IROps::OP_ENDBLOCK;
        };
        ssize_t ScanIdx = static_cast<ssize_t>(BlockOps.size()) - 2;
        while (ScanIdx >= 0 && IsIgnorableMetaOp(BlockOps[ScanIdx].second->Op)) {
          --ScanIdx;
        }
        if (ScanIdx >= 0 && BlockOps[ScanIdx].second->Op == IR::IROps::OP_STORECONTEXT) {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(BlockOps[ScanIdx].first);
          if (Store->Class == IR::RegClass::GPR && BlockOps[ScanIdx].second->Size == IR::OpSize::i64Bit &&
              Store->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
            DeferredSyscallRipStoreIdx = static_cast<size_t>(ScanIdx);
          }
        }
      }
      if (BlockHasNZCVSelect[BlockIndex]) {
        // Z2 W570: Lazy-allocate FusedNZCVSelects only when a select actually fuses.
        auto IsFusableSubSelectCond = [](IR::CondClass C) noexcept {
          switch (C) {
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
          case IR::CondClass::AL: return true;
          default: return false;
          }
        };
        auto IsFusableTestSelectCond = [](IR::CondClass C) noexcept {
          switch (C) {
          case IR::CondClass::EQ:
          case IR::CondClass::NEQ:
          case IR::CondClass::MI:
          case IR::CondClass::PL:
          case IR::CondClass::SLT:
          case IR::CondClass::SGE:
          case IR::CondClass::AL: return true;
          default: return false;
          }
        };
        auto OverwritesReg = [&](IR::Ref N, const IR::IROp_Header* H, IR::PhysicalRegister R) -> bool {
          if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
            return false;
          }
          if (!(IR::PhysicalRegister(N) == R)) {
            return false;
          }
          if (H->Op == IR::IROps::OP_LOADREGISTER) {
            const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
            if (H->Size == IR::OpSize::i64Bit && LR->Class == IR::RegClass::GPR &&
                R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg == LR->Reg) {
              return false;
            }
          }
          return true;
        };

        std::optional<LoweringContext::FusedNZCVSelectInfo> ActiveCmp;
        bool ActiveIsTestZ = false;
        std::optional<IR::PhysicalRegister> Cmp1Reg;
        std::optional<IR::PhysicalRegister> Cmp2Reg;
        for (size_t OpIdx = 0; OpIdx < BlockOps.size(); ++OpIdx) {
          const auto [Node, Header] = BlockOps[OpIdx];
          switch (Header->Op) {
          case IR::IROps::OP_SUBNZCV: {
            ActiveCmp.reset();
            ActiveIsTestZ = false;
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              const auto* Op = IR.GetOp<IR::IROp_SubNZCV>(Node);
              ActiveCmp = LoweringContext::FusedNZCVSelectInfo {Op->Src1, Op->Src2, Header->Size, false};
              Cmp1Reg = PhysicalRegForValue(IR, Op->Src1);
              Cmp2Reg = PhysicalRegForValue(IR, Op->Src2);
            }
            break;
          }
          case IR::IROps::OP_SUBWITHFLAGS: {
            ActiveCmp.reset();
            ActiveIsTestZ = false;
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              const auto* Op = IR.GetOp<IR::IROp_SubWithFlags>(Node);
              const auto R1 = PhysicalRegForValue(IR, Op->Src1);
              const auto R2 = PhysicalRegForValue(IR, Op->Src2);
              if (!((R1 && OverwritesReg(Node, Header, *R1)) || (R2 && OverwritesReg(Node, Header, *R2)))) {
                ActiveCmp = LoweringContext::FusedNZCVSelectInfo {Op->Src1, Op->Src2, Header->Size, false};
                Cmp1Reg = R1;
                Cmp2Reg = R2;
              }
            }
            break;
          }
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ: {
            ActiveCmp.reset();
            ActiveIsTestZ = false;
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              IR::OrderedNodeWrapper S1 {};
              IR::OrderedNodeWrapper S2 {};
              if (Header->Op == IR::IROps::OP_TESTNZ) {
                const auto* Op = IR.GetOp<IR::IROp_TestNZ>(Node);
                S1 = Op->Src1;
                S2 = Op->Src2;
              } else {
                const auto* Op = IR.GetOp<IR::IROp_TestZ>(Node);
                S1 = Op->Src1;
                S2 = Op->Src2;
                ActiveIsTestZ = true;
              }
              ActiveCmp = LoweringContext::FusedNZCVSelectInfo {S1, S2, Header->Size, true};
              Cmp1Reg = PhysicalRegForValue(IR, S1);
              Cmp2Reg = PhysicalRegForValue(IR, S2);
            }
            break;
          }
          case IR::IROps::OP_NZCVSELECT:
          case IR::IROps::OP_NZCVSELECTINCREMENT: {
            const IR::CondClass Cond = (Header->Op == IR::IROps::OP_NZCVSELECT)
                                         ? IR.GetOp<IR::IROp_NZCVSelect>(Node)->Cond
                                         : IR.GetOp<IR::IROp_NZCVSelectIncrement>(Node)->Cond;
            if (ActiveCmp.has_value()) {
              // OP_TESTZ clears N=V=0 (FlagOps.cpp), so it must only fuse for EQ/NEQ/AL
              // (matching DeferredCondJumpTail); MI/PL/SLT/SGE would inspect (S1 & S2) <s 0.
              const bool Fusable = ActiveCmp->IsTest
                                     ? (ActiveIsTestZ
                                          ? (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ || Cond == IR::CondClass::AL)
                                          : IsFusableTestSelectCond(Cond))
                                     : IsFusableSubSelectCond(Cond);
              if (Fusable) {
                if (FusedNZCVSelects.empty()) {
                  FusedNZCVSelects.assign(BlockOps.size(), std::nullopt);
                }
                FusedNZCVSelects[OpIdx] = *ActiveCmp;
              }
              if ((Cmp1Reg && OverwritesReg(Node, Header, *Cmp1Reg)) ||
                  (Cmp2Reg && OverwritesReg(Node, Header, *Cmp2Reg))) {
                ActiveCmp.reset();
              }
            }
            break;
          }
          case IR::IROps::OP_ADDNZCV:
          case IR::IROps::OP_ADDWITHFLAGS:
          case IR::IROps::OP_ANDWITHFLAGS:
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_AXFLAG:
          case IR::IROps::OP_CARRYINVERT:
          case IR::IROps::OP_RMIFNZCV:
          case IR::IROps::OP_SETSMALLNZV:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_ADCNZCV:
          case IR::IROps::OP_SBBNZCV:
          case IR::IROps::OP_ADCWITHFLAGS:
          case IR::IROps::OP_SBBWITHFLAGS:
          case IR::IROps::OP_ADCZEROWITHFLAGS:
          case IR::IROps::OP_SHIFTFLAGS:
          case IR::IROps::OP_ROTATEFLAGS:
          case IR::IROps::OP_INVALIDATEFLAGS:
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMTSO:
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_WASMLOADMEMTSO:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMTSO:
          case IR::IROps::OP_DIV:
          case IR::IROps::OP_UDIV:
          case IR::IROps::OP_ATOMICSWAP:
          case IR::IROps::OP_ATOMICFETCHADD:
          case IR::IROps::OP_ATOMICFETCHSUB:
          case IR::IROps::OP_ATOMICFETCHAND:
          case IR::IROps::OP_ATOMICFETCHCLR:
          case IR::IROps::OP_ATOMICFETCHOR:
          case IR::IROps::OP_ATOMICFETCHXOR:
          case IR::IROps::OP_ATOMICFETCHNEG:
          case IR::IROps::OP_CAS:
          case IR::IROps::OP_CASPAIR:
          case IR::IROps::OP_SYSCALL:
          case IR::IROps::OP_WASMSYSCALL:
          case IR::IROps::OP_THUNK:
          case IR::IROps::OP_BREAK:
          case IR::IROps::OP_CPUID:
          case IR::IROps::OP_CALLBACKRETURN:
          case IR::IROps::OP_MEMSET:
          case IR::IROps::OP_MEMCPY:
          case IR::IROps::OP_WASMREPMEMSET32:
          case IR::IROps::OP_WASMREPMEMCPY32:
          case IR::IROps::OP_LOADCONTEXT:
          case IR::IROps::OP_LOADCONTEXTPAIR:
          case IR::IROps::OP_LOADCONTEXTINDEXED:
          case IR::IROps::OP_STORECONTEXT:
          case IR::IROps::OP_STORECONTEXTPAIR:
          case IR::IROps::OP_STORECONTEXTINDEXED:
          case IR::IROps::OP_CONTEXTCLEAR:
          case IR::IROps::OP_FCMP:
          case IR::IROps::OP_CMPPAIRZ:
          case IR::IROps::OP_RDRAND:
          case IR::IROps::OP_POP:
          case IR::IROps::OP_POPTWO:
          case IR::IROps::OP_PUSHTWO:
          case IR::IROps::OP_LOADMEMPAIR:
          case IR::IROps::OP_XGETBV:
          case IR::IROps::OP_F64SINCOS:
          case IR::IROps::OP_F80SINCOS:
            ActiveCmp.reset();
            break;
          default:
            if (ActiveCmp.has_value() &&
                ((Cmp1Reg && OverwritesReg(Node, Header, *Cmp1Reg)) ||
                 (Cmp2Reg && OverwritesReg(Node, Header, *Cmp2Reg)))) {
              ActiveCmp.reset();
            }
            break;
          }
        }
      }
      // H1-w296: Pre-scan each guest instruction in this block for non-LOCK
      // scalar GPR RMW pairs (OP_WASMLOADMEMTSO + OP_STOREMEMTSO). Keep prior
      // flags live across RMW loads so #PF at RMW_PC commits exact prefix flags.
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (memory_snapshot() && !isolated_rmw() && BlockMemOpCount[BlockIndex] >= 2u) {
        std::optional<size_t> PendingLoadIdx;
        IR::OpSize PendingLoadSize = IR::OpSize::i8Bit;
        bool InsnHasOtherMem = false;
        for (size_t K = 0; K < BlockOps.size(); ++K) {
          const auto [KNode, KOp] = BlockOps[K];
          switch (KOp->Op) {
          case IR::IROps::OP_GUESTOPCODE:
            PendingLoadIdx.reset();
            InsnHasOtherMem = false;
            break;
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMPAIR:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMPAIR:
          case IR::IROps::OP_PUSH:
          case IR::IROps::OP_POP:
          case IR::IROps::OP_PUSHTWO:
          case IR::IROps::OP_POPTWO:
          case IR::IROps::OP_WASMCHECKALIGNMENT:
            InsnHasOtherMem = true;
            PendingLoadIdx.reset();
            break;
          case IR::IROps::OP_WASMLOADMEMTSO: {
            const auto* L = IR.GetOp<IR::IROp_WasmLoadMemTSO>(KNode);
            if (!InsnHasOtherMem && !PendingLoadIdx.has_value() && L->Class == IR::RegClass::GPR &&
                (KOp->Size == IR::OpSize::i8Bit || KOp->Size == IR::OpSize::i16Bit ||
                 KOp->Size == IR::OpSize::i32Bit || KOp->Size == IR::OpSize::i64Bit)) {
              PendingLoadIdx = K;
              PendingLoadSize = KOp->Size;
            } else {
              PendingLoadIdx.reset();
              InsnHasOtherMem = true;
            }
            break;
          }
          case IR::IROps::OP_STOREMEMTSO: {
            const auto* S = IR.GetOp<IR::IROp_StoreMemTSO>(KNode);
            if (!InsnHasOtherMem && PendingLoadIdx.has_value() && S->Class == IR::RegClass::GPR &&
                KOp->Size == PendingLoadSize) {
              if (IsRmwPairedLoad.size() <= *PendingLoadIdx) {
                IsRmwPairedLoad.resize(BlockOps.size(), 0);
              }
              IsRmwPairedLoad[*PendingLoadIdx] = 1;
              if (IsRmwPairedStore.size() <= K) {
                IsRmwPairedStore.resize(BlockOps.size(), 0);
              }
              IsRmwPairedStore[K] = 1;
            }
            PendingLoadIdx.reset();
            InsnHasOtherMem = true;
            break;
          }
          default:
            break;
          }
        }
      }
#endif
      // Z2 W570: ColdLoadFlagReplays already cleared above; lazy-allocate DeadFlagDowngrade on write.
      bool HasColdEdgeReplay = false;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      HasColdEdgeReplay = memory_snapshot() && BlockIndex < BlockColdEdgeFlagReplays.size() &&
                          BlockColdEdgeFlagReplays[BlockIndex].has_value();
#endif
      const bool SkipDeadFlagLoop =
        !BlockHasFlagOp[BlockIndex] && !BlockHasNZCVSelect[BlockIndex] && !HasColdEdgeReplay &&
        (!BlockHasShiftOp[BlockIndex] || Blocks.size() == 1 || FlagsLiveIn.empty()
#if defined(WAFEX_SNAPSHOT_COMPILER)
         || !memory_snapshot() || isolated_rmw()
#else
         || true
#endif
        );
      if (!SkipDeadFlagLoop) {
      DeadFlagSkip.assign(BlockOps.size(), 0);
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (HasColdEdgeReplay) {
        ColdEdgeReplayMasks.assign(BlockOps.size(), 0);
        uint8_t M = BlockColdEdgeFlagReplays[BlockIndex]->MissingMask;
        for (size_t Fwd = 0; Fwd < BlockOps.size() && M != 0; ++Fwd) {
          const auto* H = BlockOps[Fwd].second;
          switch (H->Op) {
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMPAIR:
          case IR::IROps::OP_LOADMEMTSO:
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_WASMLOADMEMTSO:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMPAIR:
          case IR::IROps::OP_STOREMEMTSO:
          case IR::IROps::OP_PUSH:
          case IR::IROps::OP_POP:
          case IR::IROps::OP_PUSHTWO:
          case IR::IROps::OP_POPTWO:
          case IR::IROps::OP_VLOADVECTORELEMENT:
          case IR::IROps::OP_VSTOREVECTORELEMENT:
          case IR::IROps::OP_VLOADNONTEMPORAL:
          case IR::IROps::OP_WASMVLOADNONTEMPORAL:
          case IR::IROps::OP_VSTORENONTEMPORAL:
          case IR::IROps::OP_VSTORENONTEMPORALPAIR:
          case IR::IROps::OP_WASMCHECKALIGNMENT:
            ColdEdgeReplayMasks[Fwd] = M;
            break;
          case IR::IROps::OP_SUBNZCV:
          case IR::IROps::OP_ADDNZCV:
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
          case IR::IROps::OP_ANDWITHFLAGS:
          case IR::IROps::OP_SUBWITHFLAGS:
          case IR::IROps::OP_ADDWITHFLAGS:
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_FCMP:
            M = static_cast<uint8_t>(M & ~FlagBit_NZCV);
            break;
          case IR::IROps::OP_STOREPF:
            M = static_cast<uint8_t>(M & ~FlagBit_PF);
            break;
          case IR::IROps::OP_STOREAF:
            M = static_cast<uint8_t>(M & ~FlagBit_AF);
            break;
          default:
            break;
          }
        }
      }
#endif
      auto& IsColdReplayProducer = Scratch.IsColdReplayProducer;
      if (!IsColdReplayProducer.empty()) {
        IsColdReplayProducer.clear();
      }
      auto TryMatchColdLoadFlagReplay = [&](size_t LoadIdx) -> std::optional<Wasm64::LoweringContext::ColdLoadFlagReplayState> {
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (!memory_snapshot() || isolated_rmw()) {
          return std::nullopt;
        }
        auto IsPlainGpr = [](IR::PhysicalRegister R) {
          if (R.IsInvalid()) return false;
          return R.AsRegClass() == IR::RegClass::GPR ||
                 (R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg <= 17u);
        };
        auto ClobbersLocal = [&](size_t Idx, uint32_t L) {
          const auto [N, H] = BlockOps[Idx];
          if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) return false;
          const IR::PhysicalRegister R(N);
          return IsPlainGpr(R) && LocalForRegister(R) == L;
        };
        bool HasCarryInvert = false;
        // H2-w359b: Track OP_RMIFNZCV (e.g. inc/dec CF preserve in W227
        // stc_inc__*/stc_dec__*) and OP_STORENZCV/OP_TESTNZ/OP_TESTZ per guest
        // instruction boundary (OP_GUESTOPCODE).
        // - AddSub rejects ANY intervening RMIF/STORENZCV/TESTNZ/TESTZ (same or
        //   later guest instruction), keeping explicit saved_cf restore for inc/dec.
        // - ShrImm/ShlImm/SarImm allow same-instruction RMIF/TESTNZ (their own
        //   SetCFDirect / SetRFLAG(OF) sequence), while rejecting any
        //   RMIF/STORENZCV/TESTNZ/TESTZ from a DIFFERENT (later) guest instruction.
        bool SawRmifThisInsn = false;
        bool SawRmifOtherInsn = false;
        bool SawNzcvThisInsn = false;
        bool SawNzcvOtherInsn = false;
        const size_t Limit = LoadIdx > 24 ? LoadIdx - 24 : 0;
        for (size_t Scan = LoadIdx; Scan-- > Limit;) {
          const auto [SNode, SH] = BlockOps[Scan];
          const auto SOp = SH->Op;
          if (SOp == IR::IROps::OP_CARRYINVERT) {
            HasCarryInvert = !HasCarryInvert;
            continue;
          }
          if (SOp == IR::IROps::OP_ADDWITHFLAGS || SOp == IR::IROps::OP_SUBWITHFLAGS) {
            const bool SIsDeferred = (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                                     (DeferredCondTail && (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                                     (DeferredReturnFlags && (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
            if (SIsDeferred || SawRmifThisInsn || SawRmifOtherInsn ||
                SawNzcvThisInsn || SawNzcvOtherInsn ||
                (SH->Size != IR::OpSize::i32Bit && SH->Size != IR::OpSize::i64Bit)) {
              return std::nullopt;
            }
            if (SNode->GetUses() == 0) {
              return std::nullopt;
            }
            const IR::PhysicalRegister DReg(SNode);
            if (!IsPlainGpr(DReg)) {
              return std::nullopt;
            }
            IR::OrderedNodeWrapper Src1W {}, Src2W {};
            const bool IsSub = (SOp == IR::IROps::OP_SUBWITHFLAGS);
            if (!IsSub) {
              const auto* A = IR.GetOp<IR::IROp_AddWithFlags>(SNode);
              Src1W = A->Src1; Src2W = A->Src2;
            } else {
              const auto* S = IR.GetOp<IR::IROp_SubWithFlags>(SNode);
              Src1W = S->Src1; Src2W = S->Src2;
            }
            if (Src1W.IsInvalid() || Src2W.IsInvalid()) {
              return std::nullopt;
            }
            IR::PhysicalRegister S1Reg {IR::RegClass::Invalid, 0};
            if (Src1W.IsImmediate()) {
              S1Reg = IR::PhysicalRegister(Src1W);
            } else {
              const auto* S1H = IR.GetOp<IR::IROp_Header>(Src1W);
              if (S1H->Op == IR::IROps::OP_INLINECONSTANT || S1H->Op == IR::IROps::OP_CONSTANT) {
                return std::nullopt;
              }
              S1Reg = IR::PhysicalRegister(IR.GetNode(Src1W));
            }
            if (!IsPlainGpr(S1Reg)) {
              return std::nullopt;
            }
            Wasm64::LoweringContext::ColdLoadFlagReplayState St {};
            St.Width = (SH->Size == IR::OpSize::i32Bit) ? 32u : 64u;
            St.IsSub = IsSub;
            St.InvertCarry = (!IsSub) ^ HasCarryInvert;
            St.DestLocal = LocalForRegister(DReg);
            St.Src1Local = LocalForRegister(S1Reg);
            St.Src1IsDest = (St.Src1Local == St.DestLocal);
            if (Src2W.IsImmediate()) {
              const IR::PhysicalRegister S2Reg(Src2W);
              if (!IsPlainGpr(S2Reg)) {
                return std::nullopt;
              }
              St.Src2Local = LocalForRegister(S2Reg);
              if (St.Src1IsDest && St.Src2Local == St.DestLocal) {
                return std::nullopt;
              }
            } else {
              const auto* S2H = IR.GetOp<IR::IROp_Header>(Src2W);
              if (S2H->Op == IR::IROps::OP_INLINECONSTANT) {
                St.Src2IsImm = true;
                St.Src2Imm = static_cast<uint64_t>(IR.GetOp<IR::IROp_InlineConstant>(Src2W)->Constant);
              } else if (S2H->Op == IR::IROps::OP_CONSTANT) {
                St.Src2IsImm = true;
                St.Src2Imm = static_cast<uint64_t>(IR.GetOp<IR::IROp_Constant>(Src2W)->Constant);
              } else {
                const IR::PhysicalRegister S2Reg(IR.GetNode(Src2W));
                if (!IsPlainGpr(S2Reg)) {
                  return std::nullopt;
                }
                St.Src2Local = LocalForRegister(S2Reg);
                if (St.Src1IsDest && St.Src2Local == St.DestLocal) {
                  return std::nullopt;
                }
              }
            }
            for (size_t Mid = Scan + 1; Mid < LoadIdx; ++Mid) {
              if (ClobbersLocal(Mid, St.DestLocal)) return std::nullopt;
              if (!St.Src1IsDest && ClobbersLocal(Mid, St.Src1Local)) {
                const auto [MN, MH] = BlockOps[Mid];
                if (MH->Op == IR::IROps::OP_STOREREGISTER) {
                  const auto ValW = IR.GetOp<IR::IROp_StoreRegister>(MN)->Value;
                  const bool SameAsDest = !ValW.IsInvalid() && (
                    (!ValW.IsImmediate() && IR.GetNode(ValW) == SNode) ||
                    (ValW.IsImmediate() && IsPlainGpr(IR::PhysicalRegister(ValW)) &&
                     LocalForRegister(IR::PhysicalRegister(ValW)) == St.DestLocal)
                  );
                  if (SameAsDest) {
                    St.Src1IsDest = true;
                  } else {
                    return std::nullopt;
                  }
                } else {
                  return std::nullopt;
                }
              }
              if (!St.Src2IsImm && ClobbersLocal(Mid, St.Src2Local)) return std::nullopt;
            }
            if (St.Src1IsDest && !St.Src2IsImm && St.Src2Local == St.DestLocal) {
              return std::nullopt;
            }
            if (IsColdReplayProducer.empty()) {
              IsColdReplayProducer.assign(BlockOps.size(), 0);
            }
            IsColdReplayProducer[Scan] = 1;
            return St;
          }
          if ((SOp == IR::IROps::OP_LSHR || SOp == IR::IROps::OP_LSHL || SOp == IR::IROps::OP_ASHR) &&
              !HasCarryInvert && !SawRmifOtherInsn && !SawNzcvOtherInsn) {
            // H2-w340 / H2-w364: Match shr/shl/sar reg, imm (1 <= Shift < Width)
            // when the pre-shift source survives in a non-clobbered plain GPR
            // (directly or via an immediate preceding OP_COPY).
            if (SH->Size != IR::OpSize::i32Bit && SH->Size != IR::OpSize::i64Bit) {
              return std::nullopt;
            }
            IR::OrderedNodeWrapper ShiftSrc1W {}, ShiftSrc2W {};
            auto ReplayKind = Wasm64::LoweringContext::ColdLoadFlagReplayState::Kind::ShrImm;
            if (SOp == IR::IROps::OP_LSHR) {
              const auto* Shift = IR.GetOp<IR::IROp_Lshr>(SNode);
              if (!Shift) return std::nullopt;
              ShiftSrc1W = Shift->Src1;
              ShiftSrc2W = Shift->Src2;
              ReplayKind = Wasm64::LoweringContext::ColdLoadFlagReplayState::Kind::ShrImm;
            } else if (SOp == IR::IROps::OP_LSHL) {
              const auto* Shift = IR.GetOp<IR::IROp_Lshl>(SNode);
              if (!Shift) return std::nullopt;
              ShiftSrc1W = Shift->Src1;
              ShiftSrc2W = Shift->Src2;
              ReplayKind = Wasm64::LoweringContext::ColdLoadFlagReplayState::Kind::ShlImm;
            } else {
              const auto* Shift = IR.GetOp<IR::IROp_Ashr>(SNode);
              if (!Shift) return std::nullopt;
              ShiftSrc1W = Shift->Src1;
              ShiftSrc2W = Shift->Src2;
              ReplayKind = Wasm64::LoweringContext::ColdLoadFlagReplayState::Kind::SarImm;
            }
            if (ShiftSrc2W.IsInvalid() || ShiftSrc2W.IsImmediate()) {
              return std::nullopt;
            }
            const auto* ShiftH = IR.GetOp<IR::IROp_Header>(ShiftSrc2W);
            uint64_t ShiftVal = 0;
            if (ShiftH->Op == IR::IROps::OP_INLINECONSTANT) {
              ShiftVal = static_cast<uint64_t>(IR.GetOp<IR::IROp_InlineConstant>(ShiftSrc2W)->Constant);
            } else if (ShiftH->Op == IR::IROps::OP_CONSTANT) {
              ShiftVal = static_cast<uint64_t>(IR.GetOp<IR::IROp_Constant>(ShiftSrc2W)->Constant);
            } else {
              return std::nullopt;
            }
            const uint32_t Width = (SH->Size == IR::OpSize::i32Bit) ? 32u : 64u;
            if (ShiftVal == 0 || ShiftVal >= Width) {
              return std::nullopt;
            }
            const IR::PhysicalRegister DReg(SNode);
            if (!IsPlainGpr(DReg) || ShiftSrc1W.IsInvalid()) {
              return std::nullopt;
            }
            const IR::PhysicalRegister S1Reg = ShiftSrc1W.IsImmediate()
              ? IR::PhysicalRegister(ShiftSrc1W)
              : IR::PhysicalRegister(IR.GetNode(ShiftSrc1W));
            if (!IsPlainGpr(S1Reg)) {
              return std::nullopt;
            }
            uint32_t DestLocal = LocalForRegister(DReg);
            uint32_t Src1Local = LocalForRegister(S1Reg);
            size_t CheckFrom = Scan + 1;
            if (Src1Local == DestLocal) {
              // Trace back over an immediate preceding OP_COPY (e.g. mov rax, rdx; shr/shl/sar rax, 6).
              bool FoundCopy = false;
              const size_t CopyLim = Scan > 4 ? Scan - 4 : 0;
              for (size_t CScan = Scan; CScan-- > CopyLim;) {
                const auto [CN, CH] = BlockOps[CScan];
                if (CH->Op == IR::IROps::OP_GUESTOPCODE || CH->Op == IR::IROps::OP_CONSTANT ||
                    CH->Op == IR::IROps::OP_INLINECONSTANT || CH->Op == IR::IROps::OP_INVALIDATEFLAGS) {
                  continue;
                }
                const bool CopySizeOk = (CH->Size == IR::OpSize::i64Bit) ||
                                        (Width == 32u && CH->Size == IR::OpSize::i32Bit);
                if (CH->Op == IR::IROps::OP_COPY && CopySizeOk &&
                    IsPlainGpr(IR::PhysicalRegister(CN)) &&
                    LocalForRegister(IR::PhysicalRegister(CN)) == DestLocal) {
                  const auto* Copy = IR.GetOp<IR::IROp_Copy>(CN);
                  if (Copy && !Copy->Source.IsInvalid()) {
                    const IR::PhysicalRegister CSrc = Copy->Source.IsImmediate()
                      ? IR::PhysicalRegister(Copy->Source)
                      : IR::PhysicalRegister(IR.GetNode(Copy->Source));
                    if (IsPlainGpr(CSrc) && LocalForRegister(CSrc) != DestLocal) {
                      Src1Local = LocalForRegister(CSrc);
                      CheckFrom = CScan + 1;
                      FoundCopy = true;
                    }
                  }
                }
                break;
              }
              if (!FoundCopy) {
                return std::nullopt; // destructive shift with no surviving source copy
              }
            }
            for (size_t Mid = CheckFrom; Mid < LoadIdx; ++Mid) {
              if (ClobbersLocal(Mid, Src1Local)) {
                return std::nullopt;
              }
            }
            Wasm64::LoweringContext::ColdLoadFlagReplayState St {};
            St.ReplayKind = ReplayKind;
            St.ShiftAmt = static_cast<uint8_t>(ShiftVal);
            St.Width = Width;
            St.DestLocal = DestLocal;
            St.Src1Local = Src1Local;
            return St;
          }
          switch (SOp) {
          case IR::IROps::OP_GUESTOPCODE:
            SawRmifOtherInsn = SawRmifOtherInsn || SawRmifThisInsn;
            SawNzcvOtherInsn = SawNzcvOtherInsn || SawNzcvThisInsn;
            SawRmifThisInsn = false;
            SawNzcvThisInsn = false;
            break;
          case IR::IROps::OP_INVALIDATEFLAGS:
          case IR::IROps::OP_STOREPF:
          case IR::IROps::OP_STOREAF:
            break;
          case IR::IROps::OP_RMIFNZCV:
            SawRmifThisInsn = true;
            break;
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
            SawNzcvThisInsn = true;
            break;
          case IR::IROps::OP_CONSTANT:
          case IR::IROps::OP_INLINECONSTANT:
          case IR::IROps::OP_ADD:
          case IR::IROps::OP_SUB:
          case IR::IROps::OP_LSHL:
          case IR::IROps::OP_LSHR:
          case IR::IROps::OP_ASHR:
          case IR::IROps::OP_XOR:
          case IR::IROps::OP_AND:
          case IR::IROps::OP_OR:
          case IR::IROps::OP_BFE:
          case IR::IROps::OP_SBFE:
          case IR::IROps::OP_LOADCONTEXT:
          case IR::IROps::OP_LOADREGISTER:
          case IR::IROps::OP_STOREREGISTER:
          case IR::IROps::OP_COPY:
          case IR::IROps::OP_WASMCHECKALIGNMENT:
            break;
          default:
            return std::nullopt;
          }
        }
#else
        (void)LoadIdx;
#endif
        return std::nullopt;
      };
      // H2-w334: Return the exact bitmask of flags STILL missing at a faulting
      // memory op in SuccBi (instead of bool -> FlagBit_All), so e.g. a loop
      // back-edge whose header runs OP_STORENZCV + OP_STOREPF before OP_LOADMEM
      // only materializes AF instead of forcing all 34 dead NZCV ops eager.
      // Z2 W542: Single L1-resident op classification table replacing both the
      // 67-case SuccEdgeMissingFaultFlags switch and 61 unconditional cases of
      // the 98-case deadflag_rmw main reverse loop (100% bit-identical).
      enum DeadFlagInfoBits : uint8_t {
        kDfTouch = 1u << 0,
        kDfSuccFault = 1u << 1,
        kDfSuccClearNzcv = 1u << 2,
        kDfSuccClearPf = 1u << 3,
        kDfSuccClearAf = 1u << 4,
        kDfMainBarrierAll = 1u << 5,
        kDfMainClearNzcv = 1u << 6,
        kDfMainSetNzcv = 1u << 7,
      };
      static constexpr auto kDeadFlagInfo = []() constexpr {
        std::array<uint8_t, kTgpTableSize> T {};
        auto Set = [&](IR::IROps Op, uint8_t Bits) constexpr {
          const size_t Idx = static_cast<size_t>(Op);
          if (Idx < kTgpTableSize) {
            T[Idx] |= Bits;
          }
        };
        const IR::IROps TouchOps[] = {
          IR::IROps::OP_ADC, IR::IROps::OP_ADCNZCV, IR::IROps::OP_ADCWITHFLAGS, IR::IROps::OP_ADCZERO,
          IR::IROps::OP_ADCZEROWITHFLAGS, IR::IROps::OP_ADDNZCV, IR::IROps::OP_ADDWITHFLAGS, IR::IROps::OP_ANDWITHFLAGS,
          IR::IROps::OP_ATOMICFETCHADD, IR::IROps::OP_ATOMICFETCHAND, IR::IROps::OP_ATOMICFETCHCLR, IR::IROps::OP_ATOMICFETCHNEG,
          IR::IROps::OP_ATOMICFETCHOR, IR::IROps::OP_ATOMICFETCHSUB, IR::IROps::OP_ATOMICFETCHXOR, IR::IROps::OP_ATOMICSWAP,
          IR::IROps::OP_AXFLAG, IR::IROps::OP_BREAK, IR::IROps::OP_CACHELINECLEAN, IR::IROps::OP_CACHELINECLEAR,
          IR::IROps::OP_CACHELINEZERO, IR::IROps::OP_CALLBACKRETURN, IR::IROps::OP_CARRYINVERT, IR::IROps::OP_CAS,
          IR::IROps::OP_CASPAIR, IR::IROps::OP_CMPPAIRZ, IR::IROps::OP_CONDADDNZCV, IR::IROps::OP_CONDJUMP,
          IR::IROps::OP_CONDSUBNZCV, IR::IROps::OP_CONTEXTCLEAR, IR::IROps::OP_CPUID, IR::IROps::OP_DIV,
          IR::IROps::OP_EXITFUNCTION, IR::IROps::OP_FCMP, IR::IROps::OP_JUMP, IR::IROps::OP_LOADAF,
          IR::IROps::OP_LOADCONTEXT, IR::IROps::OP_LOADCONTEXTINDEXED, IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_LOADMEM,
          IR::IROps::OP_LOADMEMPAIR, IR::IROps::OP_LOADMEMTSO, IR::IROps::OP_LOADNZCV, IR::IROps::OP_LOADPF,
          IR::IROps::OP_MEMCPY, IR::IROps::OP_MEMSET, IR::IROps::OP_NEG, IR::IROps::OP_NZCVSELECT,
          IR::IROps::OP_NZCVSELECTINCREMENT, IR::IROps::OP_NZCVSELECTV, IR::IROps::OP_PARITY, IR::IROps::OP_POP,
          IR::IROps::OP_POPTWO, IR::IROps::OP_PUSH, IR::IROps::OP_PUSHTWO, IR::IROps::OP_RMIFNZCV,
          IR::IROps::OP_RMWHANDLE, IR::IROps::OP_ROTATEFLAGS, IR::IROps::OP_SBB, IR::IROps::OP_SBBNZCV,
          IR::IROps::OP_SBBWITHFLAGS, IR::IROps::OP_SELECT, IR::IROps::OP_SETSMALLNZV, IR::IROps::OP_SHIFTFLAGS,
          IR::IROps::OP_STOREAF, IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_STOREMEM, IR::IROps::OP_STOREMEMPAIR,
          IR::IROps::OP_STOREMEMTSO, IR::IROps::OP_STORENZCV, IR::IROps::OP_STOREPF, IR::IROps::OP_SUBNZCV,
          IR::IROps::OP_SUBWITHFLAGS, IR::IROps::OP_SYSCALL, IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ,
          IR::IROps::OP_THUNK, IR::IROps::OP_UDIV, IR::IROps::OP_VLOADNONTEMPORAL, IR::IROps::OP_VLOADVECTORELEMENT,
          IR::IROps::OP_VLOADVECTORGATHERMASKED, IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS, IR::IROps::OP_VLOADVECTORMASKED, IR::IROps::OP_VSTORENONTEMPORAL,
          IR::IROps::OP_VSTORENONTEMPORALPAIR, IR::IROps::OP_VSTOREVECTORELEMENT, IR::IROps::OP_VSTOREVECTORMASKED, IR::IROps::OP_WASMCHECKALIGNMENT,
          IR::IROps::OP_WASMCHECKMXCSR, IR::IROps::OP_WASMCHECKX87PENDINGINVALID, IR::IROps::OP_WASMCHECKXSTATE, IR::IROps::OP_WASMLOADMEM,
          IR::IROps::OP_WASMLOADMEMTSO, IR::IROps::OP_WASMLOADVECTORMASKED, IR::IROps::OP_WASMREPMEMCPY32, IR::IROps::OP_WASMREPMEMSET32,
          IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_WASMX87WAIT,
        };
        for (auto Op : TouchOps) Set(Op, kDfTouch);
        const IR::IROps SuccFaultOps[] = {
          IR::IROps::OP_LOADMEM, IR::IROps::OP_LOADMEMPAIR, IR::IROps::OP_LOADMEMTSO, IR::IROps::OP_WASMLOADMEM,
          IR::IROps::OP_WASMLOADMEMTSO, IR::IROps::OP_STOREMEM, IR::IROps::OP_STOREMEMPAIR, IR::IROps::OP_STOREMEMTSO,
          IR::IROps::OP_PUSH, IR::IROps::OP_POP, IR::IROps::OP_PUSHTWO, IR::IROps::OP_POPTWO,
          IR::IROps::OP_VLOADVECTORELEMENT, IR::IROps::OP_VSTOREVECTORELEMENT, IR::IROps::OP_VLOADNONTEMPORAL, IR::IROps::OP_VSTORENONTEMPORAL,
          IR::IROps::OP_VSTORENONTEMPORALPAIR, IR::IROps::OP_CAS, IR::IROps::OP_CASPAIR, IR::IROps::OP_ATOMICSWAP,
          IR::IROps::OP_ATOMICFETCHADD, IR::IROps::OP_ATOMICFETCHSUB, IR::IROps::OP_ATOMICFETCHAND, IR::IROps::OP_ATOMICFETCHCLR,
          IR::IROps::OP_ATOMICFETCHOR, IR::IROps::OP_ATOMICFETCHXOR, IR::IROps::OP_ATOMICFETCHNEG, IR::IROps::OP_MEMSET,
          IR::IROps::OP_MEMCPY, IR::IROps::OP_WASMREPMEMSET32, IR::IROps::OP_WASMREPMEMCPY32, IR::IROps::OP_DIV,
          IR::IROps::OP_UDIV, IR::IROps::OP_RMWHANDLE, IR::IROps::OP_BREAK, IR::IROps::OP_SYSCALL,
          IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_CPUID, IR::IROps::OP_THUNK, IR::IROps::OP_CALLBACKRETURN,
          IR::IROps::OP_LOADCONTEXTINDEXED, IR::IROps::OP_STORECONTEXTINDEXED, IR::IROps::OP_CONTEXTCLEAR, IR::IROps::OP_VLOADVECTORMASKED,
          IR::IROps::OP_WASMLOADVECTORMASKED, IR::IROps::OP_VSTOREVECTORMASKED, IR::IROps::OP_VLOADVECTORGATHERMASKED, IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS,
          IR::IROps::OP_CACHELINEZERO, IR::IROps::OP_CACHELINECLEAR, IR::IROps::OP_CACHELINECLEAN, IR::IROps::OP_WASMCHECKALIGNMENT,
          IR::IROps::OP_WASMCHECKXSTATE, IR::IROps::OP_WASMCHECKX87PENDINGINVALID, IR::IROps::OP_WASMX87WAIT, IR::IROps::OP_WASMCHECKMXCSR,
        };
        for (auto Op : SuccFaultOps) Set(Op, kDfSuccFault);
        const IR::IROps SuccClearNzcvOps[] = {
          IR::IROps::OP_SUBNZCV, IR::IROps::OP_ADDNZCV, IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ,
          IR::IROps::OP_ANDWITHFLAGS, IR::IROps::OP_SUBWITHFLAGS, IR::IROps::OP_ADDWITHFLAGS, IR::IROps::OP_STORENZCV,
          IR::IROps::OP_FCMP,
        };
        for (auto Op : SuccClearNzcvOps) Set(Op, kDfSuccClearNzcv);
        Set(IR::IROps::OP_STOREPF, kDfSuccClearPf);
        Set(IR::IROps::OP_STOREAF, kDfSuccClearAf);
        const IR::IROps MainBarrierOps[] = {
          IR::IROps::OP_BREAK, IR::IROps::OP_CPUID, IR::IROps::OP_CALLBACKRETURN, IR::IROps::OP_SYSCALL,
          IR::IROps::OP_WASMSYSCALL, IR::IROps::OP_THUNK, IR::IROps::OP_MEMSET, IR::IROps::OP_MEMCPY,
          IR::IROps::OP_WASMREPMEMSET32, IR::IROps::OP_WASMREPMEMCPY32, IR::IROps::OP_DIV, IR::IROps::OP_UDIV,
          IR::IROps::OP_RMWHANDLE, IR::IROps::OP_ATOMICSWAP, IR::IROps::OP_ATOMICFETCHADD, IR::IROps::OP_ATOMICFETCHSUB,
          IR::IROps::OP_ATOMICFETCHAND, IR::IROps::OP_ATOMICFETCHCLR, IR::IROps::OP_ATOMICFETCHOR, IR::IROps::OP_ATOMICFETCHXOR,
          IR::IROps::OP_ATOMICFETCHNEG, IR::IROps::OP_CAS, IR::IROps::OP_CASPAIR, IR::IROps::OP_STOREMEMPAIR,
          IR::IROps::OP_PUSH, IR::IROps::OP_POP, IR::IROps::OP_PUSHTWO, IR::IROps::OP_POPTWO,
          IR::IROps::OP_VLOADVECTORELEMENT, IR::IROps::OP_VSTOREVECTORELEMENT, IR::IROps::OP_VLOADNONTEMPORAL, IR::IROps::OP_VSTORENONTEMPORAL,
          IR::IROps::OP_VSTORENONTEMPORALPAIR, IR::IROps::OP_VLOADVECTORMASKED, IR::IROps::OP_WASMLOADVECTORMASKED, IR::IROps::OP_VSTOREVECTORMASKED,
          IR::IROps::OP_VLOADVECTORGATHERMASKED, IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS, IR::IROps::OP_CACHELINEZERO, IR::IROps::OP_CACHELINECLEAR,
          IR::IROps::OP_CACHELINECLEAN, IR::IROps::OP_WASMCHECKALIGNMENT, IR::IROps::OP_WASMCHECKXSTATE, IR::IROps::OP_WASMCHECKX87PENDINGINVALID,
          IR::IROps::OP_WASMX87WAIT, IR::IROps::OP_WASMCHECKMXCSR, IR::IROps::OP_LOADCONTEXTINDEXED, IR::IROps::OP_STORECONTEXTINDEXED,
          IR::IROps::OP_CONTEXTCLEAR,
        };
        for (auto Op : MainBarrierOps) Set(Op, kDfMainBarrierAll);
        const IR::IROps MainClearNzcvOps[] = {
          IR::IROps::OP_ADDNZCV, IR::IROps::OP_TESTNZ, IR::IROps::OP_TESTZ, IR::IROps::OP_STORENZCV,
        };
        for (auto Op : MainClearNzcvOps) Set(Op, kDfMainClearNzcv);
        const IR::IROps MainSetNzcvOps[] = {
          IR::IROps::OP_NZCVSELECTV, IR::IROps::OP_NEG, IR::IROps::OP_ADC, IR::IROps::OP_SBB,
          IR::IROps::OP_ADCZERO, IR::IROps::OP_ADCZEROWITHFLAGS, IR::IROps::OP_SHIFTFLAGS, IR::IROps::OP_ROTATEFLAGS,
        };
        for (auto Op : MainSetNzcvOps) Set(Op, kDfMainSetNzcv);
        return T;
      }();
      auto SuccEdgeMissingFaultFlags = [&](int32_t SuccBi, uint8_t EdgeLive) -> uint8_t {
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (!memory_snapshot() || EdgeLive == FlagBit_All || SuccBi < 0 ||
            static_cast<size_t>(SuccBi) >= Blocks.size()) {
          return 0;
        }
        // Covered by zero-hot-cost ColdEdgeFlagReplay from our DeferredCondJumpTail.
        if (static_cast<size_t>(SuccBi) < BlockColdEdgeFlagReplays.size() &&
            BlockColdEdgeFlagReplays[SuccBi].has_value()) {
          return 0;
        }
        uint8_t StillMissing = static_cast<uint8_t>(FlagBit_All & ~EdgeLive);
        const auto SOps = std::span<const std::pair<IR::Ref, const IR::IROp_Header*>>(Scratch.AllOps)
                              .subspan(Blocks[SuccBi].OpStart, Blocks[SuccBi].OpTermLen);
        for (const auto& [SN, SH] : SOps) {
          const uint8_t DfF = kDeadFlagInfo[static_cast<size_t>(SH->Op)];
          if ((DfF & (kDfSuccFault | kDfSuccClearNzcv | kDfSuccClearPf | kDfSuccClearAf)) == 0u) {
            continue;
          }
          if ((DfF & kDfSuccFault) != 0u) {
            return StillMissing;
          }
          if ((DfF & kDfSuccClearNzcv) != 0u) {
            StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_NZCV);
          } else if ((DfF & kDfSuccClearPf) != 0u) {
            StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_PF);
          } else {
            StillMissing = static_cast<uint8_t>(StillMissing & ~FlagBit_AF);
          }
          if (StillMissing == 0) return 0;
        }
#else
        (void)SuccBi;
        (void)EdgeLive;
#endif
        return 0;
      };
      uint8_t Live = FlagBit_All;
      auto IsFusedSelectOperand = [&](size_t FromIdx, IR::Ref Target) noexcept -> bool {
        if (!BlockHasNZCVSelect[BlockIndex]) {
          return false;
        }
        for (size_t K = FromIdx + 1; K < FusedNZCVSelects.size(); ++K) {
          if (!FusedNZCVSelects[K].has_value()) {
            continue;
          }
          const auto& F = *FusedNZCVSelects[K];
          if ((!F.Cmp1.IsInvalid() && !F.Cmp1.IsImmediate() && IR.GetNode(F.Cmp1) == Target) ||
              (!F.Cmp2.IsInvalid() && !F.Cmp2.IsImmediate() && IR.GetNode(F.Cmp2) == Target)) {
            return true;
          }
        }
        return false;
      };
      // Z2 W573: Hoist HasAnyDeferred and vector sizes out of the deadflag_rmw backward loop
      // so non-deferred blocks short-circuit in a single branch (100% byte-exact).
      const bool HasAnyDeferred =
        DeferredTail.has_value() || DeferredCondTail.has_value() || DeferredReturnFlags.has_value();
      auto IsOpDeferred = [&](size_t Idx) noexcept -> bool {
        return HasAnyDeferred &&
               ((DeferredTail && DeferredTail->ShouldSkip(Idx)) ||
                (DeferredCondTail && (Idx == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Idx))) ||
                (DeferredReturnFlags && (Idx == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Idx))));
      };
      const bool HasFlagsLiveIn = !FlagsLiveIn.empty();
      const size_t IsRmwLoadSz = IsRmwPairedLoad.size();
      for (size_t Rev = BlockOps.size(); Rev-- > 0;) {
        const auto [Node, Header] = BlockOps[Rev];
        const uint8_t DfF = kDeadFlagInfo[static_cast<size_t>(Header->Op)];
        if (DfF == 0u) {
          continue;
        }
        if ((DfF & kDfMainBarrierAll) != 0u) {
          Live = FlagBit_All;
          continue;
        }
        if ((DfF & kDfMainSetNzcv) != 0u) {
          Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          continue;
        }
        if ((DfF & kDfMainClearNzcv) != 0u) {
          if (!IsOpDeferred(Rev) && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          continue;
        }
        const bool IsDeferred = IsOpDeferred(Rev);
        switch (Header->Op) {
        case IR::IROps::OP_WASMLOADMEMTSO:
          if (Rev < IsRmwLoadSz && IsRmwPairedLoad[Rev]) {
            Live = FlagBit_All;
          } else if (Live != FlagBit_All) {
            if (auto R = TryMatchColdLoadFlagReplay(Rev)) {
              if (ColdLoadFlagReplays.empty()) {
                ColdLoadFlagReplays.assign(BlockOps.size(), std::nullopt);
              }
              ColdLoadFlagReplays[Rev] = *R;
            } else {
              Live = FlagBit_All;
            }
          }
          break;
        case IR::IROps::OP_JUMP: {
          if (HasFlagsLiveIn) {
            const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
            const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value);
            Live = (Target >= 0) ? FlagsLiveIn[Target] : FlagBit_All;
            if (Live != FlagBit_All) {
              Live = static_cast<uint8_t>(Live | SuccEdgeMissingFaultFlags(Target, Live));
            }
          } else {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_CONDJUMP: {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
          if (HasFlagsLiveIn) {
            const int32_t TIdx = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
            const int32_t FIdx = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
            uint8_t TLive = (TIdx >= 0) ? FlagsLiveIn[TIdx] : FlagBit_All;
            uint8_t FLive = (FIdx >= 0) ? FlagsLiveIn[FIdx] : FlagBit_All;
            if (TLive != FlagBit_All) {
              TLive = static_cast<uint8_t>(TLive | SuccEdgeMissingFaultFlags(TIdx, TLive));
            }
            if (FLive != FlagBit_All) {
              FLive = static_cast<uint8_t>(FLive | SuccEdgeMissingFaultFlags(FIdx, FLive));
            }
            Live = static_cast<uint8_t>(TLive | FLive);
          } else {
            Live = FlagBit_All;
          }
          if (Jump->FromNZCV) {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        }
        case IR::IROps::OP_EXITFUNCTION:
          if (HasFlagsLiveIn && InternalExitTarget[BlockIndex] >= 0) {
            Live = FlagsLiveIn[InternalExitTarget[BlockIndex]];
          } else {
            Live = FlagBit_All;
          }
          break;
        case IR::IROps::OP_LOADMEM:
        case IR::IROps::OP_LOADMEMPAIR:
        case IR::IROps::OP_LOADMEMTSO:
        case IR::IROps::OP_WASMLOADMEM:
        case IR::IROps::OP_STOREMEM:
        case IR::IROps::OP_STOREMEMTSO:
          if (Live != FlagBit_All) {
            if (auto R = TryMatchColdLoadFlagReplay(Rev)) {
              if (ColdLoadFlagReplays.empty()) {
                ColdLoadFlagReplays.assign(BlockOps.size(), std::nullopt);
              }
              ColdLoadFlagReplays[Rev] = *R;
            } else {
              Live = FlagBit_All;
            }
          }
          break;
        case IR::IROps::OP_LOADCONTEXT: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_LOADCONTEXTPAIR: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_STOREAF:
          if (!IsDeferred && (Live & FlagBit_AF) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Node);
            if (!StoreAF->Value.IsInvalid() && !StoreAF->Value.IsImmediate()) {
              const IR::Ref ValNode = IR.GetNode(StoreAF->Value);
              if (ValNode->GetUses() == 1) {
                const size_t Limit = Rev > 32 ? Rev - 32 : 0;
                for (size_t Scan = Rev; Scan-- > Limit;) {
                  if (BlockOps[Scan].first == ValNode) {
                    const auto ScanOp = BlockOps[Scan].second->Op;
                    const bool ScanIsDeferred =
                      (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                      (DeferredCondTail &&
                       (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                      (DeferredReturnFlags &&
                       (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                    if (!ScanIsDeferred && (ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT) &&
                        BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                      const IR::PhysicalRegister HelperDest(ValNode);
                      if (!HelperDest.IsInvalid() &&
                          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
                           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister))) {
                        DeadFlagSkip[Scan] = 1;
                      }
                    }
                    break;
                  }
                }
              }
            }
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_AF);
          break;
        case IR::IROps::OP_STOREPF:
          if (!IsDeferred && (Live & FlagBit_PF) == 0) {
            DeadFlagSkip[Rev] = 1;
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_PF);
          break;
        case IR::IROps::OP_SUBNZCV:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(Node);
            auto TrySkipFlagArg = [&](IR::OrderedNodeWrapper Arg) {
              if (Arg.IsInvalid() || Arg.IsImmediate()) {
                return;
              }
              const IR::Ref ValNode = IR.GetNode(Arg);
              if (ValNode->GetUses() != 1 || IsFusedSelectOperand(Rev, ValNode)) {
                return;
              }
              const size_t Limit = Rev > 32 ? Rev - 32 : 0;
              for (size_t Scan = Rev; Scan-- > Limit;) {
                if (BlockOps[Scan].first == ValNode) {
                  const auto ScanOp = BlockOps[Scan].second->Op;
                  const bool ScanIsDeferred =
                    (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                    (DeferredCondTail &&
                     (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                    (DeferredReturnFlags &&
                     (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                  if (!ScanIsDeferred &&
                      (ScanOp == IR::IROps::OP_MULH || ScanOp == IR::IROps::OP_UMULH ||
                       ScanOp == IR::IROps::OP_SBFE || ScanOp == IR::IROps::OP_BFE ||
                       ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT ||
                       ScanOp == IR::IROps::OP_LSHR) &&
                      BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                    const IR::PhysicalRegister HelperDest(ValNode);
                    if (!HelperDest.IsInvalid() &&
                        (HelperDest.AsRegClass() == IR::RegClass::GPR ||
                         HelperDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                      DeadFlagSkip[Scan] = 1;
                    }
                  }
                  break;
                }
              }
            };
            TrySkipFlagArg(Sub->Src1);
            TrySkipFlagArg(Sub->Src2);
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_FCMP:
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_ADDWITHFLAGS:
        case IR::IROps::OP_SUBWITHFLAGS:
        case IR::IROps::OP_ANDWITHFLAGS:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            bool CanSkip = false;
            const IR::PhysicalRegister ResDest(Node);
            const bool SafeDest =
              !ResDest.IsInvalid() &&
              (ResDest.AsRegClass() == IR::RegClass::GPR ||
               (ResDest.AsRegClass() == IR::RegClass::GPRFixed && ResDest.Reg == GuestPFRegister));
            if (SafeDest) {
              const uint32_t Uses = Node->GetUses();
              if (Uses == 0) {
                CanSkip = true;
              } else if (Uses == 1) {
                const size_t ScanEnd = std::min(BlockOps.size(), Rev + 16);
                for (size_t Scan = Rev + 1; Scan < ScanEnd; ++Scan) {
                  if (!DeadFlagSkip[Scan]) {
                    continue;
                  }
                  const auto* ScanH = BlockOps[Scan].second;
                  if (ScanH->Op == IR::IROps::OP_STOREPF) {
                    const auto* PF = IR.GetOp<IR::IROp_StorePF>(BlockOps[Scan].first);
                    if (!PF->Value.IsInvalid() && !PF->Value.IsImmediate() && IR.GetNode(PF->Value) == Node) {
                      CanSkip = true;
                      break;
                    }
                  } else if (ScanH->Op == IR::IROps::OP_STOREAF) {
                    const auto* AF = IR.GetOp<IR::IROp_StoreAF>(BlockOps[Scan].first);
                    if (!AF->Value.IsInvalid() && !AF->Value.IsImmediate() && IR.GetNode(AF->Value) == Node) {
                      CanSkip = true;
                      break;
                    }
                  } else if (ScanH->Op == IR::IROps::OP_SUBNZCV || ScanH->Op == IR::IROps::OP_ADDNZCV ||
                             ScanH->Op == IR::IROps::OP_TESTNZ || ScanH->Op == IR::IROps::OP_TESTZ) {
                    const uint8_t NumArgs = static_cast<uint8_t>(kTempGprMeta[static_cast<size_t>(ScanH->Op)] & 0x0Fu);
                    for (uint8_t A = 0; A < NumArgs; ++A) {
                      if (!ScanH->Args[A].IsInvalid() && !ScanH->Args[A].IsImmediate() &&
                          IR.GetNode(ScanH->Args[A]) == Node) {
                        // A fused OP_NZCVSELECT* still emits the skipped compare's operand node.
                        if (!IsFusedSelectOperand(Rev, Node)) {
                          CanSkip = true;
                        }
                        break;
                      }
                    }
                    if (CanSkip) {
                      break;
                    }
                  }
                }
              }
            }
            if (CanSkip && (Rev >= IsColdReplayProducer.size() || !IsColdReplayProducer[Rev])) {
              DeadFlagSkip[Rev] = 1;
            } else {
              if (DeadFlagDowngrade.empty()) {
                DeadFlagDowngrade.assign(BlockOps.size(), 0);
              }
              DeadFlagDowngrade[Rev] = 1;
            }
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_RMIFNZCV:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* Rmif = IR.GetOp<IR::IROp_RmifNZCV>(Node);
            if (!Rmif->Src.IsInvalid() && !Rmif->Src.IsImmediate()) {
              const IR::Ref ValNode = IR.GetNode(Rmif->Src);
              if (ValNode->GetUses() == 1) {
                const size_t Limit = Rev > 32 ? Rev - 32 : 0;
                for (size_t Scan = Rev; Scan-- > Limit;) {
                  if (BlockOps[Scan].first == ValNode) {
                    const auto ScanOp = BlockOps[Scan].second->Op;
                    const bool ScanIsDeferred =
                      (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                      (DeferredCondTail &&
                       (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                      (DeferredReturnFlags &&
                       (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                    if (!ScanIsDeferred &&
                        (ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT ||
                         ScanOp == IR::IROps::OP_LSHR || ScanOp == IR::IROps::OP_BFE) &&
                        BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                      const IR::PhysicalRegister HelperDest(ValNode);
                      if (!HelperDest.IsInvalid() && HelperDest.AsRegClass() == IR::RegClass::GPR) {
                        DeadFlagSkip[Scan] = 1;
                      }
                    }
                    break;
                  }
                }
              }
            }
          } else {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_CARRYINVERT:
        case IR::IROps::OP_SETSMALLNZV:
        case IR::IROps::OP_CONDSUBNZCV:
        case IR::IROps::OP_CONDADDNZCV:
        case IR::IROps::OP_AXFLAG:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
          } else {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_CMPPAIRZ:
          Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          break;
        case IR::IROps::OP_ADCNZCV:
        case IR::IROps::OP_SBBNZCV:
        case IR::IROps::OP_ADCWITHFLAGS:
        case IR::IROps::OP_SBBWITHFLAGS:
        case IR::IROps::OP_LOADNZCV: {
          // H2-w342: FusedNZCVSelect/RFCE can leave OP_LOADNZCV with zero live uses
          // (e.g. qsort cmp_u32 L93-97: `local.get 11; extend; and 0xf0000000; set 16`).
          // Skip emitting it and avoid spuriously keeping FlagBit_NZCV live upstream.
          bool DeadLoadNZCV = (Node->GetUses() == 0);
          if (!DeadLoadNZCV && Node->GetUses() == 1) {
            const size_t ScanEnd = std::min(BlockOps.size(), Rev + 16);
            for (size_t Scan = Rev + 1; Scan < ScanEnd; ++Scan) {
              if (!DeadFlagSkip[Scan]) {
                continue;
              }
              const auto* ScanH = BlockOps[Scan].second;
              if (ScanH->Op == IR::IROps::OP_STORENZCV) {
                const auto* SNZ = IR.GetOp<IR::IROp_StoreNZCV>(BlockOps[Scan].first);
                if (!SNZ->Value.IsInvalid() && !SNZ->Value.IsImmediate() && IR.GetNode(SNZ->Value) == Node) {
                  DeadLoadNZCV = true;
                  break;
                }
              }
            }
          }
          if (!IsDeferred && DeadLoadNZCV) {
            DeadFlagSkip[Rev] = 1;
          } else {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        }
        case IR::IROps::OP_SELECT:
        case IR::IROps::OP_NZCVSELECT:
        case IR::IROps::OP_NZCVSELECTINCREMENT:
          if (Rev >= FusedNZCVSelects.size() || !FusedNZCVSelects[Rev].has_value()) {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_LOADPF:
        case IR::IROps::OP_PARITY:
          Live = static_cast<uint8_t>(Live | FlagBit_PF);
          break;
        case IR::IROps::OP_LOADAF:
          Live = static_cast<uint8_t>(Live | FlagBit_AF);
          break;
        default:
          break;
        }
      }
      }
    }
    // C1 W132: borrow instead of deep-copying TargetBlocks & MissReplayNodes.
    const DirectJumpTableInfo* DirectJumpTable = nullptr;
    if (!SelfLoopBranch && !DeferredTail && Context.NextBlockIndex.has_value() &&
        BlockIndex < BlockDirectJumpTables.size() && BlockDirectJumpTables[BlockIndex].has_value()) {
      DirectJumpTable = &(*BlockDirectJumpTables[BlockIndex]);
      const uint64_t FirstPage = DirectJumpTable->TableAddr & ~WasmMemoryPageMask;
      const uint64_t LastPage =
        (DirectJumpTable->TableAddr + DirectJumpTable->TargetBlocks.size() * sizeof(uint64_t) - 1) & ~WasmMemoryPageMask;
      for (uint64_t Page = FirstPage; Page <= LastPage; Page += WasmMemoryPageSize) {
        if (std::find(ExtraCodePages.begin(), ExtraCodePages.end(), Page) == ExtraCodePages.end()) {
          ExtraCodePages.push_back(Page);
        }
      }
    }
    auto BlockOps = BlockFullOps(BlockIndex);
    auto& LiveAfterGpr = Scratch.LiveAfterGpr;
    if (!LiveAfterGpr.empty()) LiveAfterGpr.clear();
    const uint64_t ProfBlkT1 = PhaseProf ? PhaseProfileNowNs() : 0;
    if (PhaseProf) {
      PhaseProf->IrDeadFlagRmwNs += ProfBlkT1 - ProfBlkT0;
    }
    auto& ElideExtLoad = Scratch.ElideExtLoad;
    if (!ElideExtLoad.empty()) ElideExtLoad.clear();
    // Z3-w279: Exact upward-exposed temp GPR live-in mask for ActiveMruPlan cold tail
    // replay starting at MruColdStart (shared with EmitBlockOp for hot-path multi-load
    // dead-address consumption).
    size_t MruColdStart = BlockOps.size();
    uint32_t MruColdLiveIn = 0;
    if (!CheckTF) {
      uint32_t DeferredReadGprMask = 0;
      if (DeferredTail) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DeferredTail->Cmp1) |
                               TempGPRMaskForWrapper(IR, DeferredTail->Cmp2);
        for (const auto& [RN, RO] : DeferredTail->ReplayNodes) {
          DeferredReadGprMask |= ReadTempGPRMask(IR, RN, RO);
        }
      }
      if (DeferredCondTail) {
        for (size_t K = 0; K < BlockOps.size(); ++K) {
          if (K == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(K)) {
            DeferredReadGprMask |= ReadTempGPRMask(IR, BlockOps[K].first, BlockOps[K].second);
          }
        }
      }
      if (DeferredReturnFlags) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DeferredReturnFlags->Src1) |
                               TempGPRMaskForWrapper(IR, DeferredReturnFlags->Src2);
        for (size_t K = 0; K < BlockOps.size(); ++K) {
          if (K == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(K)) {
            DeferredReadGprMask |= ReadTempGPRMask(IR, BlockOps[K].first, BlockOps[K].second);
          }
        }
      }
      if (DirectJumpTable) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DirectJumpTable->IndexWrapper);
      }
      if (ActiveMruPlan.has_value()) {
        if (BlockIndex == ActiveMruPlan->LoadBlock) {
          MruColdStart = ActiveMruPlan->LoadIdx;
          // Z3-w273: For a single-load GPR MRU loop, the cold miss tail reuses
          // WasmMemFastAddrLocal directly (ReuseMruMissAddr) instead of re-reading
          // Load->Addr/Offset, so excluding LoadIdx from DeferredReadGprMask lets
          // hot-path OP_LOADMEM consume a dead address temp and drop `local.tee`.
          if (ActiveMruPlan->SingleMemOpInLoadBlock &&
              HasMruPageCache && Context.FastMem != nullptr &&
              GuestAddressSize == IR::OpSize::i64Bit &&
              !SystemImports.DirectFlatGuestMemory && !HasHoistedStackPage &&
              ReadOnlyMemory.TranslatePage == nullptr && !CheckTF &&
              MruColdStart < BlockOps.size()) {
            const auto [LdNode, LdHdr] = BlockOps[MruColdStart];
            if ((LdHdr->Op == IR::IROps::OP_LOADMEM &&
                 IR.GetOp<IR::IROp_LoadMem>(LdNode)->Class == IR::RegClass::GPR) ||
                (LdHdr->Op == IR::IROps::OP_LOADMEMTSO &&
                 IR.GetOp<IR::IROp_LoadMemTSO>(LdNode)->Class == IR::RegClass::GPR)) {
              ++MruColdStart;
            }
          }
        } else if (ActiveMruPlan->IsSplit && BlockIndex == ActiveMruPlan->LastBlock) {
          MruColdStart = ActiveMruPlan->B1LoadIdx;
        }
        // Z3-w279: Compute exact upward-exposed temp GPR live-ins across
        // [MruColdStart .. end) instead of blindly unioning every read into
        // block-exit Live. Temps defined inside [MruColdStart .. CurOpIndex)
        // and dead afterward (e.g. py_re LUT/bitmap 2-load, zlib crc32) are
        // recomputed on cold retry from MruColdStart and can drop `local.tee`.
        for (size_t K = BlockOps.size(); K-- > MruColdStart;) {
          if (K < DeadFlagSkip.size() && DeadFlagSkip[K]) {
            continue;
          }
          const auto [KNode, KHdr] = BlockOps[K];
          const uint32_t KDefMask = DefTempGPRMask(IR, KNode, KHdr);
          uint32_t KReadMask = ReadTempGPRMask(IR, KNode, KHdr);
          if (K < FusedNZCVSelects.size() && FusedNZCVSelects[K].has_value()) {
            KReadMask |= TempGPRMaskForWrapper(IR, FusedNZCVSelects[K]->Cmp1) |
                         TempGPRMaskForWrapper(IR, FusedNZCVSelects[K]->Cmp2);
          }
          const bool IsDeferredSkipped =
            (DeferredTail && DeferredTail->ShouldSkip(K)) ||
            (DeferredCondTail && DeferredCondTail->ShouldSkip(K)) ||
            (DeferredReturnFlags && DeferredReturnFlags->ShouldSkip(K));
          if (!IsDeferredSkipped) {
            MruColdLiveIn &= ~KDefMask;
          }
          MruColdLiveIn |= KReadMask;
        }
        DeferredReadGprMask |= MruColdLiveIn;
      }

      LiveAfterGpr.resize(BlockOps.size());
      uint32_t Live = (BlockIndex < TempGPRLiveOut.size() ? TempGPRLiveOut[BlockIndex] : ~0u) | DeferredReadGprMask;
      // Z2 W558: Hoist empty-vector flags and inline single-lookup common path (~98% of IR ops)
      // replacing separate DefTempGPRMask() + ReadTempGPRMask() calls per op.
      const size_t DeadSkipSz = DeadFlagSkip.size();
      const size_t FusedSelSz = FusedNZCVSelects.size();
      for (size_t Rev = BlockOps.size(); Rev-- > 0;) {
        LiveAfterGpr[Rev] = Live;
        if (Rev < DeadSkipSz && DeadFlagSkip[Rev]) {
          continue;
        }
        const auto [OpNode, OpHeader] = BlockOps[Rev];
        const size_t OpIdx = static_cast<size_t>(OpHeader->Op);
        const uint8_t TgpF = kTempGprOpFlags[OpIdx];
        if ((TgpF & kTgpSkipMarker) != 0u) {
          continue;
        }
        uint32_t DefMask = 0u;
        uint32_t ReadMask = 0u;
        if ((TgpF & (kTgpReadExtra | kTgpDefExtra)) == 0u) {
          const uint8_t Meta = kTempGprMeta[OpIdx];
          if ((Meta & 0x10u) != 0u) {
            DefMask = TempGPRBit(IR::PhysicalRegister(OpNode));
          }
          const uint8_t NumArgs = static_cast<uint8_t>(Meta & 0x0Fu);
          for (uint8_t A = 0; A < NumArgs; ++A) {
            ReadMask |= TempGPRMaskForWrapper(IR, OpHeader->Args[A]);
          }
        } else {
          DefMask = DefTempGPRMask(IR, OpNode, OpHeader);
          ReadMask = ReadTempGPRMask(IR, OpNode, OpHeader);
        }
        if (Rev < FusedSelSz && FusedNZCVSelects[Rev].has_value()) {
          ReadMask |= TempGPRMaskForWrapper(IR, FusedNZCVSelects[Rev]->Cmp1) |
                      TempGPRMaskForWrapper(IR, FusedNZCVSelects[Rev]->Cmp2);
        }
        Live = (Live & ~DefMask) | ReadMask;
      }

      if (CacheExtGPR && BlockHasLoadContext[BlockIndex]) {
        // Z2 W571: Lazy-allocate ElideExtLoad only when a load actually qualifies,
        // and reuse kTempGprOpFlags/kTempGprMeta in the inner alias scan loop.
        auto IsSafeReadWriteAliasOp = [](IR::IROps Op) noexcept {
          switch (Op) {
          case IR::IROps::OP_ADD:
          case IR::IROps::OP_SUB:
          case IR::IROps::OP_MUL:
          case IR::IROps::OP_XOR:
          case IR::IROps::OP_AND:
          case IR::IROps::OP_OR:
          case IR::IROps::OP_LSHL:
          case IR::IROps::OP_LSHR:
          case IR::IROps::OP_ASHR:
          case IR::IROps::OP_ROR:
          case IR::IROps::OP_ADDSHIFT:
          case IR::IROps::OP_SUBSHIFT:
          case IR::IROps::OP_ANDSHIFT:
          case IR::IROps::OP_ORLSHL:
          case IR::IROps::OP_ORLSHR:
          case IR::IROps::OP_XORSHIFT:
          case IR::IROps::OP_WASMADDRSCALEADD:
          case IR::IROps::OP_NOT:
          case IR::IROps::OP_NEG:
          case IR::IROps::OP_COPY:
          case IR::IROps::OP_BFE:
          case IR::IROps::OP_SBFE:
          case IR::IROps::OP_BFI:
          case IR::IROps::OP_EXTR:
          case IR::IROps::OP_WASMMADD:
          case IR::IROps::OP_WASMBITFIELDANDSHIFT:
          case IR::IROps::OP_WASMROTXOR:
          case IR::IROps::OP_WASMXORMUL:
          case IR::IROps::OP_WASMMASKALU:
          case IR::IROps::OP_WASMSHIFTALU:
          case IR::IROps::OP_WASMBITSELECT:
          case IR::IROps::OP_WASMEXTENDALU:
          case IR::IROps::OP_WASMMINMAX:
          case IR::IROps::OP_WASMABS:
          case IR::IROps::OP_WASMTHREEWAYCMP:
            return true;
          default:
            return false;
          }
        };
        for (size_t i = 0; i < BlockOps.size(); ++i) {
          const auto [Node, Header] = BlockOps[i];
          if (Header->Op != IR::IROps::OP_LOADCONTEXT) {
            continue;
          }
          if ((i < DeadFlagSkip.size() && DeadFlagSkip[i]) ||
              (DeferredTail && DeferredTail->ShouldSkip(i)) ||
              (DeferredCondTail && DeferredCondTail->ShouldSkip(i)) ||
              (DeferredReturnFlags && DeferredReturnFlags->ShouldSkip(i))) {
            continue;
          }
          const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
          if (Load->Class != IR::RegClass::GPR) {
            continue;
          }
          const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, Header->Size);
          if (!ExtIdx.has_value()) {
            continue;
          }
          const IR::PhysicalRegister Dest(Node);
          if (Dest.AsRegClass() != IR::RegClass::GPR || Dest.Reg >= Wasm64AllocatedGPRCount) {
            continue;
          }
          const uint32_t d = Dest.Reg;
          const uint32_t BitD = uint32_t {1} << d;
          constexpr uint32_t ExtBase = offsetof(FEXCore::Core::CPUState, GuestExt.ExtGPR[0]);
          const uint32_t TargetOff = ExtBase + (*ExtIdx) * 8u;
          auto ClobbersExtIdx = [&](IR::Ref OpNode, const IR::IROp_Header* OpHeader) noexcept {
            switch (OpHeader->Op) {
            case IR::IROps::OP_STORECONTEXT: {
              const auto* Store = IR.GetOp<IR::IROp_StoreContext>(OpNode);
              const uint32_t Bytes = ContextAccessBytes(OpHeader->Size);
              return Store->Offset < TargetOff + 8u && Store->Offset + Bytes > TargetOff;
            }
            case IR::IROps::OP_STORECONTEXTPAIR:
            case IR::IROps::OP_STORECONTEXTINDEXED:
            case IR::IROps::OP_CONTEXTCLEAR:
            case IR::IROps::OP_SYSCALL:
            case IR::IROps::OP_WASMSYSCALL:
            case IR::IROps::OP_THUNK:
            case IR::IROps::OP_BREAK:
            case IR::IROps::OP_CPUID:
            case IR::IROps::OP_XGETBV:
            case IR::IROps::OP_CALLBACKRETURN:
            case IR::IROps::OP_THREADREMOVECODEENTRY:
            case IR::IROps::OP_EXITFUNCTION:
              return true;
            default:
              return false;
            }
          };

          bool ExtClobbered = false;
          bool Killed = false;
          bool Safe = true;
          for (size_t j = i + 1; j < BlockOps.size(); ++j) {
            if (j < DeadSkipSz && DeadFlagSkip[j]) {
              continue;
            }
            const auto [OpNode, OpHeader] = BlockOps[j];
            const size_t JOpIdx = static_cast<size_t>(OpHeader->Op);
            const uint8_t JTgpF = kTempGprOpFlags[JOpIdx];
            if ((JTgpF & kTgpSkipMarker) != 0u) {
              continue;
            }
            uint32_t JDefMask = 0u;
            uint32_t JReadMask = 0u;
            if ((JTgpF & (kTgpReadExtra | kTgpDefExtra)) == 0u) {
              const uint8_t JMeta = kTempGprMeta[JOpIdx];
              if ((JMeta & 0x10u) != 0u) {
                JDefMask = TempGPRBit(IR::PhysicalRegister(OpNode));
              }
              const uint8_t JNumArgs = static_cast<uint8_t>(JMeta & 0x0Fu);
              for (uint8_t A = 0; A < JNumArgs; ++A) {
                JReadMask |= TempGPRMaskForWrapper(IR, OpHeader->Args[A]);
              }
            } else {
              JReadMask = ReadTempGPRMask(IR, OpNode, OpHeader);
              JDefMask = DefTempGPRMask(IR, OpNode, OpHeader);
            }
            const bool ReadsD = (JReadMask & BitD) != 0u;
            const bool DefsD = (JDefMask & BitD) != 0u;
            if (ReadsD && ExtClobbered) {
              Safe = false;
              break;
            }
            if (DefsD) {
              if (ReadsD && !IsSafeReadWriteAliasOp(OpHeader->Op)) {
                Safe = false;
                break;
              }
              Killed = true;
              break;
            }
            if (ClobbersExtIdx(OpNode, OpHeader)) {
              if (ReadsD && OpHeader->Op != IR::IROps::OP_STORECONTEXT) {
                Safe = false;
                break;
              }
              ExtClobbered = true;
            }
          }
          if (Safe) {
            if ((DeferredReadGprMask & BitD) != 0) {
              if (Killed || ExtClobbered) {
                Safe = false;
              }
            } else if (!Killed) {
              const uint32_t OutMask = BlockIndex < TempGPRLiveOut.size() ? TempGPRLiveOut[BlockIndex] : ~0u;
              if ((OutMask & BitD) != 0) {
                Safe = false;
              }
            }
          }
          if (Safe) {
            if (ElideExtLoad.empty()) {
              ElideExtLoad.assign(BlockOps.size(), -1);
            }
            ElideExtLoad[i] = static_cast<int8_t>(*ExtIdx);
          }
        }
      }
    }
    std::array<IR::Ref, 4> CoalescedNTConsumed {};
    uint32_t CoalescedNTCount = 0;
    auto EmitBlockOp = [&](size_t CurOpIndex, IR::Ref CodeNode, const IR::IROp_Header* IROp) -> bool {
      for (uint32_t I = 1; I < CoalescedNTCount; ++I) {
        if (CoalescedNTConsumed[I] == CodeNode) {
          return true;
        }
      }
      if (Context.SawTerminator) {
        // FEX may append unreachable fallback operations after a terminator.
        // Ignore only the tail of this block; later blocks still compile.
        return false;
      }
      const bool SuppressMruConsumeDead =
        ActiveMruPlan.has_value() &&
        (ActiveMruLoadBlockIndex != UINT32_MAX ||
         (Context.MruMissBreakDepth.has_value() &&
          ((BlockIndex == ActiveMruPlan->LoadBlock && CurOpIndex >= ActiveMruPlan->LoadIdx) ||
           (ActiveMruPlan->IsSplit && BlockIndex == ActiveMruPlan->LastBlock && CurOpIndex >= ActiveMruPlan->B1LoadIdx))));
      // Z3-w268: For a single-load MRU loop, the cold miss tail reuses WasmMemFastAddrLocal
      // directly (ReuseMruMissAddr) without re-reading Load->Addr, so hot-path OP_LOADMEM
      // can safely consume a dead address temp and drop `local.tee`.
      const bool CanConsumeDeadMruLoadAddr =
        ActiveMruPlan.has_value() && ActiveMruPlan->SingleMemOpInLoadBlock &&
        HasMruPageCache && Context.FastMem != nullptr && GuestAddressSize == IR::OpSize::i64Bit &&
        !SystemImports.DirectFlatGuestMemory && !HasHoistedStackPage &&
        ReadOnlyMemory.TranslatePage == nullptr &&
        Context.MruMissBreakDepth.has_value() &&
        BlockIndex == ActiveMruPlan->LoadBlock && CurOpIndex == ActiveMruPlan->LoadIdx;
      // Z3-w279: On hot-path loads strictly after MruColdStart in multi-mem-op MRU
      // loops, a dead address temp that is NOT in MruColdLiveIn is recomputed before
      // re-use if a miss jumps back to MruColdStart.
      const bool InMruHotPostLoad =
        ActiveMruPlan.has_value() && ActiveMruLoadBlockIndex == UINT32_MAX &&
        Context.MruMissBreakDepth.has_value() &&
        ((BlockIndex == ActiveMruPlan->LoadBlock && CurOpIndex > MruColdStart) ||
         (ActiveMruPlan->IsSplit && BlockIndex == ActiveMruPlan->LastBlock && CurOpIndex > MruColdStart));
      if (DeferredTail && DeferredTail->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (DeferredTail && DeferredTail->IsSubAssign && CurOpIndex == DeferredTail->SubAssignCompareIdx) {
        // Z3-w280: Set WasmDeferredRetKindLocal before updating DstLocal so
        // CodeEmitter folds `local.set DstLocal; local.get DstLocal` into `local.tee DstLocal`
        // in DeferredSubAssign loops (dec32_fixedc / ring16 / ring512, -1 op/hop).
        Function.I64Const(1);
        Function.LocalSet(WasmDeferredRetKindLocal);
        const uint32_t DstLocal = LocalForRegister(DeferredTail->SubAssignDstReg);
        if (DeferredTail->SubAssignWidth == 32u) {
          Function.LocalGet(DstLocal);
          Function.I32WrapI64();
          Function.I32Const(static_cast<int32_t>(DeferredTail->SubAssignConst));
          Function.I32Sub();
          Function.I64ExtendI32U();
          Function.LocalSet(DstLocal);
        } else {
          Function.LocalGet(DstLocal);
          Function.I64Const(static_cast<int64_t>(DeferredTail->SubAssignConst));
          Function.I64Sub();
          Function.LocalSet(DstLocal);
        }
        Context.SetKnownGPRConstant(DeferredTail->SubAssignDstReg, std::nullopt);
        return true;
      }
      if (DeferredTail && DeferredTail->IsSubAssign && !DeferredTail->SubAssignDirectDst &&
          CurOpIndex == DeferredTail->SubAssignStoreIdx) {
        return true;
      }
      auto EmitStoreFlag = [&](IR::Ref FlagNode, const IR::IROp_Header* FlagOp) {
        if (FlagOp->Op == IR::IROps::OP_STOREPF && WriteThroughPF) {
          const auto* Store = IR.GetOp<IR::IROp_StorePF>(FlagNode);
          Function.LocalGet(WasmStateParameter);
          EmitValue(Function, IR, Store->Value, GuestEntry);
          Require(Function.I64Store32(offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw)),
                  "Wasm64 could not store write-through PF state");
          return;
        }
        if (FlagOp->Op == IR::IROps::OP_STOREAF && WriteThroughAF) {
          const auto* Store = IR.GetOp<IR::IROp_StoreAF>(FlagNode);
          Function.LocalGet(WasmStateParameter);
          EmitValue(Function, IR, Store->Value, GuestEntry);
          Require(Function.I64Store32(offsetof(FEXCore::Core::CpuStateFrame, State.af_raw)),
                  "Wasm64 could not store write-through AF state");
          return;
        }
        Context.Op_StoreFlag(FlagNode, FlagOp);
      };
      auto EmitReplayMask = [&](const fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>>& Nodes, uint8_t Mask,
                                bool* TrackCarryInvert = nullptr) {
        if (Mask == 0) {
          return;
        }
        for (const auto& [ReplayNode, ReplayOp] : Nodes) {
          switch (ReplayOp->Op) {
          case IR::IROps::OP_XOR:
            if ((Mask & FlagBit_AF) != 0) Context.Op_Bitwise(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_NOT:
            if ((Mask & FlagBit_AF) != 0) Context.Op_Not(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_STOREAF:
            if ((Mask & FlagBit_AF) != 0) EmitStoreFlag(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_SUBWITHFLAGS:
          case IR::IROps::OP_ADDWITHFLAGS:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_AddSubFlags(ReplayNode, ReplayOp);
              if (TrackCarryInvert != nullptr) {
                *TrackCarryInvert = (ReplayOp->Op == IR::IROps::OP_ADDWITHFLAGS);
              }
            } else if ((Mask & FlagBit_PF) != 0) {
              Context.Op_AddSubNoFlags(ReplayNode, ReplayOp);
            }
            break;
          case IR::IROps::OP_SUBNZCV:
          case IR::IROps::OP_ADDNZCV:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_AddSubFlags(ReplayNode, ReplayOp);
              if (TrackCarryInvert != nullptr) {
                *TrackCarryInvert = (ReplayOp->Op == IR::IROps::OP_ADDNZCV);
              }
            }
            break;
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_TestFlags(ReplayNode, ReplayOp);
              if (TrackCarryInvert != nullptr && ReplayOp->Op == IR::IROps::OP_TESTNZ) {
                *TrackCarryInvert = true;
              }
            }
            break;
          case IR::IROps::OP_ANDWITHFLAGS:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_AndWithFlags(ReplayNode, ReplayOp);
              if (TrackCarryInvert != nullptr) {
                *TrackCarryInvert = true;
              }
            } else if ((Mask & FlagBit_PF) != 0) {
              Context.Op_AndNoFlags(ReplayNode, ReplayOp);
            }
            break;
          case IR::IROps::OP_STOREPF:
            if ((Mask & FlagBit_PF) != 0) EmitStoreFlag(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_SUB:
            if ((Mask & FlagBit_PF) != 0) Context.Op_Sub(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_CARRYINVERT:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_CarryArithmetic(ReplayNode, ReplayOp);
              if (TrackCarryInvert != nullptr) {
                *TrackCarryInvert = !*TrackCarryInvert;
              }
            }
            break;
          case IR::IROps::OP_CONDSUBNZCV:
            if ((Mask & FlagBit_NZCV) != 0) EmitConditionalFlags(Context, ReplayNode, ReplayOp);
            break;
          default:
            Require(false, "Wasm64 unexpected deferred condjump replay op {}", IR::GetName(ReplayOp->Op));
          }
        }
      };
      if (DeferredCondTail && CurOpIndex == DeferredCondTail->TriggerIdx) {
        if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::SubCondSub) {
          IR::IROp_CondJump GateSynthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          GateSynthetic.FromNZCV = false;
          GateSynthetic.CompareSize = DeferredCondTail->FirstCompareSize;
          GateSynthetic.Cmp1 = DeferredCondTail->FirstCmp1;
          GateSynthetic.Cmp2 = DeferredCondTail->FirstCmp2;
          GateSynthetic.Cond = DeferredCondTail->GateCond;
          EmitCondJumpCondition(Function, IR, &GateSynthetic, GuestEntry);
          if (DeferredCondTail->FallbackCondResult) {
            Function.I32Eqz();
          }

          IR::IROp_CondJump SubSynthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          SubSynthetic.FromNZCV = false;
          SubSynthetic.CompareSize = DeferredCondTail->CompareSize;
          SubSynthetic.Cmp1 = DeferredCondTail->Cmp1;
          SubSynthetic.Cmp2 = DeferredCondTail->Cmp2;
          SubSynthetic.Cond = DeferredCondTail->EffectiveCond;
          EmitCondJumpCondition(Function, IR, &SubSynthetic, GuestEntry);

          if (DeferredCondTail->FallbackCondResult) {
            Function.I32Or();
          } else {
            Function.I32And();
          }
        } else if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::Sub) {
          IR::IROp_CondJump Synthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          Synthetic.FromNZCV = false;
          Synthetic.CompareSize = DeferredCondTail->CompareSize;
          Synthetic.Cmp1 = DeferredCondTail->Cmp1;
          Synthetic.Cmp2 = DeferredCondTail->Cmp2;
          Synthetic.Cond = DeferredCondTail->EffectiveCond;

          EmitCondJumpCondition(Function, IR, &Synthetic, GuestEntry, false, true);
        } else if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::Add) {
          const uint32_t Width = IR::OpSizeAsBits(DeferredCondTail->CompareSize);
          const auto Cond = DeferredCondTail->EffectiveCond;
          if (Width == 32) {
            if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ ||
                Cond == IR::CondClass::MI || Cond == IR::CondClass::PL) {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32Add();
              switch (Cond) {
              case IR::CondClass::EQ: Function.I32Eqz(); break;
              case IR::CondClass::NEQ:
                Function.I32Const(0);
                Function.I32Ne();
                break;
              case IR::CondClass::MI:
                Function.I32Const(0);
                Function.I32LtS();
                break;
              case IR::CondClass::PL:
                Function.I32Const(0);
                Function.I32GeS();
                break;
              default: break;
              }
            } else {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              Function.I64ExtendI32U();
              Function.LocalTee(WasmScratchLocal0);
              Function.I32WrapI64();
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32Add();
              if (Cond == IR::CondClass::UGT || Cond == IR::CondClass::ULE) {
                Function.I64ExtendI32U();
                Function.LocalTee(WasmScratchLocal1);
                Function.I32WrapI64();
              }
              Function.LocalGet(WasmScratchLocal0);
              Function.I32WrapI64();
              switch (Cond) {
              case IR::CondClass::UGE: Function.I32LtU(); break;
              case IR::CondClass::ULT: Function.I32GeU(); break;
              case IR::CondClass::UGT:
                Function.I32LtU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I32WrapI64();
                Function.I32Const(0);
                Function.I32Ne();
                Function.I32And();
                break;
              case IR::CondClass::ULE:
                Function.I32GeU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I32WrapI64();
                Function.I32Eqz();
                Function.I32Or();
                break;
              default:
                Require(false, "Wasm64 unexpected deferred add32 cond {}", static_cast<uint32_t>(Cond));
                break;
              }
            }
          } else {
            if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ ||
                Cond == IR::CondClass::MI || Cond == IR::CondClass::PL) {
              EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64Add();
              switch (Cond) {
              case IR::CondClass::EQ: Function.I64Eqz(); break;
              case IR::CondClass::NEQ:
                Function.I64Const(0);
                Function.I64Ne();
                break;
              case IR::CondClass::MI:
                Function.I64Const(0);
                Function.I64LtS();
                break;
              case IR::CondClass::PL:
                Function.I64Const(0);
                Function.I64GeS();
                break;
              default: break;
              }
            } else {
              EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              Function.LocalTee(WasmScratchLocal0);
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64Add();
              if (Cond == IR::CondClass::UGT || Cond == IR::CondClass::ULE) {
                Function.LocalTee(WasmScratchLocal1);
              }
              Function.LocalGet(WasmScratchLocal0);
              switch (Cond) {
              case IR::CondClass::UGE: Function.I64LtU(); break;
              case IR::CondClass::ULT: Function.I64GeU(); break;
              case IR::CondClass::UGT:
                Function.I64LtU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I64Const(0);
                Function.I64Ne();
                Function.I32And();
                break;
              case IR::CondClass::ULE:
                Function.I64GeU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I64Eqz();
                Function.I32Or();
                break;
              default:
                Require(false, "Wasm64 unexpected deferred add64 cond {}", static_cast<uint32_t>(Cond));
                break;
              }
            }
          }
        } else {
          const uint32_t Width = IR::OpSizeAsBits(DeferredCondTail->CompareSize);
          const auto Cond = DeferredCondTail->EffectiveCond;
          const bool Same = IsSameOperand(DeferredCondTail->Cmp1, DeferredCondTail->Cmp2);
          if (Width == 32) {
            EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
            if (!Same) {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32And();
            }
            switch (Cond) {
            case IR::CondClass::EQ: Function.I32Eqz(); break;
            case IR::CondClass::NEQ:
              Function.I32Const(0);
              Function.I32Ne();
              break;
            case IR::CondClass::MI:
            case IR::CondClass::SLT:
              Function.I32Const(0);
              Function.I32LtS();
              break;
            case IR::CondClass::PL:
            case IR::CondClass::SGE:
              Function.I32Const(0);
              Function.I32GeS();
              break;
            case IR::CondClass::SLE:
              Function.I32Const(0);
              Function.I32LeS();
              break;
            case IR::CondClass::SGT:
              Function.I32Const(0);
              Function.I32GtS();
              break;
            default:
              Require(false, "Wasm64 unexpected deferred test32 cond {}", static_cast<uint32_t>(Cond));
              break;
            }
          } else {
            EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
            if (!Same) {
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64And();
            }
            if (Width < 64) {
              if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ) {
                Function.I64Const(static_cast<int64_t>((uint64_t {1} << Width) - 1));
                Function.I64And();
              } else {
                Function.I64Const(64 - Width);
                Function.I64Shl();
              }
            }
            switch (Cond) {
            case IR::CondClass::EQ: Function.I64Eqz(); break;
            case IR::CondClass::NEQ:
              Function.I64Const(0);
              Function.I64Ne();
              break;
            case IR::CondClass::MI:
            case IR::CondClass::SLT:
              Function.I64Const(0);
              Function.I64LtS();
              break;
            case IR::CondClass::PL:
            case IR::CondClass::SGE:
              Function.I64Const(0);
              Function.I64GeS();
              break;
            case IR::CondClass::SLE:
              Function.I64Const(0);
              Function.I64LeS();
              break;
            case IR::CondClass::SGT:
              Function.I64Const(0);
              Function.I64GtS();
              break;
            default:
              Require(false, "Wasm64 unexpected deferred test64 cond {}", static_cast<uint32_t>(Cond));
              break;
            }
          }
        }
        const uint8_t TMask = DeferredCondTail->ReplayMaskOnTrue;
        const uint8_t FMask = DeferredCondTail->ReplayMaskOnFalse;
        const uint8_t TDefer = DeferredCondTail->DeferExtRetOnTrue;
        const uint8_t FDefer = DeferredCondTail->DeferExtRetOnFalse;
        // C1-w157: keep DeferredCondJumpTail boolean in dedicated i32 local (both w64 & w32).
        const bool CondBranchHere = !(TMask == FMask && TDefer == FDefer);
        if (CondBranchHere) {
          Function.LocalTee(WasmDeferredCondBoolLocal);
        } else {
          Function.LocalSet(WasmDeferredCondBoolLocal);
        }
        auto EmitDeferExtRet = [&](uint8_t Kind) {
          if (Kind == 0) {
            return;
          }
          EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
          Function.LocalSet(WasmDeferredRetSrc1Local);
          EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
          Function.LocalSet(WasmDeferredRetSrc2Local);
          Function.I64Const(static_cast<int64_t>(Kind));
          Function.LocalSet(WasmDeferredRetKindLocal);
        };
        auto EmitCompareNoFlags = [&]() {
          if (DeferredCondTail->CompareOp->Op == IR::IROps::OP_ANDWITHFLAGS) {
            Context.Op_AndNoFlags(DeferredCondTail->CompareNode, DeferredCondTail->CompareOp);
          } else {
            Context.Op_AddSubNoFlags(DeferredCondTail->CompareNode, DeferredCondTail->CompareOp);
          }
        };
        // Z3-w280: When CompareDest is strictly GuestPFRegister (not a guest GPR),
        // PF is dead on Mask (`(Mask & FlagBit_PF) == 0`), and no non-skipped op
        // between TriggerIdx+1 and CondJumpIdx reads GuestPFRegister, EmitCompareNoFlags()
        // is completely dead (saves -5 ops + drops `else` on every test/je/jne loop
        // including glibc __memchr_sse2, __strlen_sse2, __strchr_sse2, py_re, py_json).
        auto CanSkipDeadPfNoFlags = [&](uint8_t Mask) -> bool {
          if (!DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV || (Mask & FlagBit_PF) != 0) {
            return false;
          }
          const IR::PhysicalRegister CD(DeferredCondTail->CompareNode);
          if (CD.IsInvalid() || CD.AsRegClass() != IR::RegClass::GPRFixed || CD.Reg != GuestPFRegister) {
            return false;
          }
          for (size_t K = DeferredCondTail->TriggerIdx + 1;
               K < DeferredCondTail->CondJumpIdx && K < BlockOps.size(); ++K) {
            if (DeferredCondTail->ShouldSkip(K)) {
              continue;
            }
            const auto [KN, KH] = BlockOps[K];
            if (KH->Op == IR::IROps::OP_GUESTOPCODE || KH->Op == IR::IROps::OP_INLINECONSTANT ||
                KH->Op == IR::IROps::OP_CONSTANT || KH->Op == IR::IROps::OP_INVALIDATEFLAGS ||
                KH->Op == IR::IROps::OP_BEGINBLOCK || KH->Op == IR::IROps::OP_ENDBLOCK) {
              continue;
            }
            IR::OrderedNodeWrapper SrcW {};
            if (KH->Op == IR::IROps::OP_STOREREGISTER) {
              SrcW = IR.GetOp<IR::IROp_StoreRegister>(KN)->Value;
            } else if (KH->Op == IR::IROps::OP_STORECONTEXT) {
              SrcW = IR.GetOp<IR::IROp_StoreContext>(KN)->Value;
            } else if (KH->Op == IR::IROps::OP_COPY) {
              SrcW = IR.GetOp<IR::IROp_Copy>(KN)->Source;
            } else if (KH->Op == IR::IROps::OP_BFE) {
              SrcW = IR.GetOp<IR::IROp_Bfe>(KN)->Src;
            } else {
              return false;
            }
            const auto SrcR = PhysicalRegForValue(IR, SrcW);
            if (!SrcR.has_value() || *SrcR == CD) {
              return false;
            }
          }
          return true;
        };
        auto EmitNoFlagsIfNeeded = [&](uint8_t Mask) {
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV &&
              (Mask & (FlagBit_NZCV | FlagBit_PF)) == 0 && !CanSkipDeadPfNoFlags(Mask)) {
            EmitCompareNoFlags();
          }
        };
        if (TMask == FMask && TDefer == FDefer) {
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
        } else if ((TMask != 0 || TDefer != 0) && FMask == 0 && FDefer == 0) {
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV && !CanSkipDeadPfNoFlags(FMask)) {
            Function.Else();
            EmitCompareNoFlags();
          }
          Function.End();
        } else if (TMask == 0 && TDefer == 0 && (FMask != 0 || FDefer != 0)) {
          Function.I32Eqz();
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, FMask);
          EmitNoFlagsIfNeeded(FMask);
          if (FDefer == 0 && (FMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(FDefer);
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV && !CanSkipDeadPfNoFlags(TMask)) {
            Function.Else();
            EmitCompareNoFlags();
          }
          Function.End();
        } else {
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
          Function.Else();
          EmitReplayMask(DeferredCondTail->ReplayNodes, FMask);
          EmitNoFlagsIfNeeded(FMask);
          if (FDefer == 0 && (FMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(FDefer);
          Function.End();
        }
        return true;
      }
      if (DeferredCondTail && DeferredCondTail->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (DeferredReturnFlags && DeferredReturnFlags->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (ColdRetTail && ColdRetTail->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (ColdRetTail && CurOpIndex == ColdRetTail->LoadIdx) {
        if (Context.SkipStackPopOps > 0) {
          --Context.SkipStackPopOps;
          ColdRetTail.reset();
          return true;
        }
        if (Context.PendingGuestRIP) {
          Context.EmitPendingGuestRIP();
        }
        if (Context.HasLocalBudget) {
          EmitFlushLocalBudget(Function);
        }
        EmitMaterializeGuestRegisters(Function, Context.ExitDirtyRegisters);
        uint64_t FlagsAndBudget =
          Context.ExactInsnBudgetMode ? static_cast<uint64_t>(Context.CurrentBlockGuestInsns) : 0ull;
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (memory_snapshot()) {
          const unsigned PrefixCompleted = snapshot_prefix(Context.CurrentGuestRIP);
          if (snapshot_normalize_carry(PrefixCompleted)) {
            FlagsAndBudget |= (1ull << 32);
          }
          const unsigned Completed =
            Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : PrefixCompleted;
          FlagsAndBudget |= (static_cast<uint64_t>(Completed & 0x7fffu) << 33);
        }
#endif
        Function.LocalGet(WasmStateParameter);
        Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
        Function.I64Const(std::bit_cast<int64_t>(FlagsAndBudget));
        ColdRetRelocs.push_back(Function.CallPlaceholder(/*Tail=*/true));
        Context.SawTerminator = true;
        return true;
      }
      if (DeferredReturnFlags && CurOpIndex == DeferredReturnFlags->AluIdx) {
        if (DeferredReturnFlags->AluSize == IR::OpSize::i32Bit) {
          EmitValue(Function, IR, DeferredReturnFlags->Src1, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc1Local);
          Function.I32WrapI64();
          EmitValue(Function, IR, DeferredReturnFlags->Src2, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc2Local);
          Function.I32WrapI64();
          if (DeferredReturnFlags->State.IsSub) {
            Function.I32Sub();
          } else {
            Function.I32Add();
          }
          Function.I64ExtendI32U();
        } else {
          EmitValue(Function, IR, DeferredReturnFlags->Src1, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc1Local);
          EmitValue(Function, IR, DeferredReturnFlags->Src2, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc2Local);
          if (DeferredReturnFlags->State.IsSub) {
            Function.I64Sub();
          } else {
            Function.I64Add();
          }
          NormalizeIntegerTop(Function, DeferredReturnFlags->AluSize);
        }
        Function.LocalSet(LocalForRegister(DeferredReturnFlags->DestReg));
        Context.ActiveDeferredReturnFlags = DeferredReturnFlags->State;
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
        return true;
      }
      if (CurOpIndex < DeadFlagSkip.size() && DeadFlagSkip[CurOpIndex]) {
        return true;
      }
      if (DirectJumpTable && CurOpIndex == DirectJumpTable->TriggerIdx && Context.Span.Next == Context.Span.Count) {
        constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
        if (Context.PendingGuestRIP) {
          Context.EmitPendingGuestRIP();
          Context.PendingGuestRIP = false;
        }
        auto EmitNormalizedJTIndex = [&]() {
          EmitValue(Function, IR, DirectJumpTable->IndexWrapper, GuestEntry);
          if (!DirectJumpTable->IndexWrapper.IsImmediate() &&
              IR.GetOp<IR::IROp_Header>(DirectJumpTable->IndexWrapper)->Size == IR::OpSize::i32Bit) {
            NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
          }
        };
        thread_local fextl::vector<uint32_t> BackwardTargets;
        if (BackwardTargets.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(BackwardTargets);
        }
        BackwardTargets.clear();
        thread_local fextl::vector<int32_t> BackwardIdx;
        if (BackwardIdx.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<int32_t>().swap(BackwardIdx);
        }
        BackwardIdx.assign(*Context.NextBlockIndex, -1);
        thread_local fextl::vector<uint32_t> TableDepths;
        if (TableDepths.capacity() > CompileScratch::kVecCapLimit) {
          fextl::vector<uint32_t>().swap(TableDepths);
        }
        TableDepths.clear();
        bool HasMiss = false;
        for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
          if (TargetBlock == kJumpTableMissBlock) {
            HasMiss = true;
          } else if (TargetBlock < *Context.NextBlockIndex && BackwardIdx[TargetBlock] < 0) {
            BackwardIdx[TargetBlock] = static_cast<int32_t>(BackwardTargets.size());
            BackwardTargets.push_back(TargetBlock);
          }
        }
        if (DirectJumpTable->ProvenInBounds) {
          uint32_t MissDepthBase = 0;
          if (HasMiss) {
            Function.Block();
            MissDepthBase = Function.CurrentControlDepth();
          }
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.Block();
          }
          const uint32_t TopDepth = Function.CurrentControlDepth();
          const uint32_t BaseForwardDepth = TopDepth - Context.BlockBodyDepth;
          const uint32_t MissExitDepth = HasMiss ? (TopDepth - MissDepthBase) : 0;
          TableDepths.reserve(DirectJumpTable->TargetBlocks.size());
          for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
            if (TargetBlock == kJumpTableMissBlock) {
              TableDepths.push_back(MissExitDepth);
            } else if (TargetBlock >= *Context.NextBlockIndex) {
              TableDepths.push_back(BaseForwardDepth + (TargetBlock - *Context.NextBlockIndex));
            } else {
              TableDepths.push_back(static_cast<uint32_t>(BackwardIdx[TargetBlock]));
            }
          }
          EmitNormalizedJTIndex();
          Function.I32WrapI64();
          Require(Function.BrTable(std::span<const uint32_t> {TableDepths.data(), TableDepths.size() - 1},
                                   TableDepths.back()),
                  "Wasm64 could not encode proven-in-bounds direct jump-table br_table");
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.End();
            Function.I64Const(BackwardTargets[b]);
            Function.LocalSet(WasmBlockIndexLocal);
            Require(Function.Br(Function.CurrentControlDepth() - Context.DispatchLoopDepth),
                    "Wasm64 could not branch from direct jump-table trampoline to dispatcher");
          }
          if (HasMiss) {
            Function.End();
            if (DirectJumpTable->MissReplayMask != 0) {
              EmitReplayMask(DirectJumpTable->MissReplayNodes, DirectJumpTable->MissReplayMask);
            }
            // Fall through to lower TriggerIdx..OP_EXITFUNCTION on the cold miss path.
          } else {
            Context.SawTerminator = true;
            return false;
          }
        } else {
          EmitNormalizedJTIndex();
          Function.I64Const(static_cast<int64_t>(DirectJumpTable->TargetBlocks.size()));
          Function.I64LtU();
          Function.IfLikely();
          const uint32_t IfDepth = Function.CurrentControlDepth();
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.Block();
          }
          const uint32_t TopDepth = Function.CurrentControlDepth();
          const uint32_t MissIfExitDepth = TopDepth - IfDepth;
          const uint32_t BaseForwardDepth = TopDepth - Context.BlockBodyDepth;
          TableDepths.reserve(DirectJumpTable->TargetBlocks.size());
          for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
            if (TargetBlock == kJumpTableMissBlock) {
              TableDepths.push_back(MissIfExitDepth);
            } else if (TargetBlock >= *Context.NextBlockIndex) {
              TableDepths.push_back(BaseForwardDepth + (TargetBlock - *Context.NextBlockIndex));
            } else {
              TableDepths.push_back(static_cast<uint32_t>(BackwardIdx[TargetBlock]));
            }
          }
          EmitNormalizedJTIndex();
          Function.I32WrapI64();
          Require(Function.BrTable(std::span<const uint32_t> {TableDepths}, MissIfExitDepth),
                  "Wasm64 could not encode direct jump-table br_table");
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.End();
            Function.I64Const(BackwardTargets[b]);
            Function.LocalSet(WasmBlockIndexLocal);
            Require(Function.Br(Function.CurrentControlDepth() - Context.DispatchLoopDepth),
                    "Wasm64 could not branch from direct jump-table trampoline to dispatcher");
          }
          Function.End();
        }
      }
      if (Context.SkipStackPushUntil != nullptr) {
        if (CodeNode == Context.SkipStackPushUntil) {
          Context.SkipStackPushUntil = nullptr;
        }
        if (IROp->Op == IR::IROps::OP_GUESTOPCODE) {
          const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(CodeNode);
          Require(Marker != nullptr, "Wasm64 GuestOpcode marker missing payload");
          Context.CurrentGuestRIP = ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
          Context.PendingGuestRIP = true;
        }
        return true;
      }

      // Keep only the last marker across register-only work. Ordinary loads
      // and stores materialize the marker in their fault arm. Flush before
      // every other operation, including all branches into internal blocks
      // that may inherit the active instruction from an earlier block.
      if (Context.PendingGuestRIP && !IsRegisterOnlyOp(IROp->Op)) {
        const bool SkippingPop =
          Context.SkipStackPopOps > 0 && (IROp->Op == IR::IROps::OP_POP || IROp->Op == IR::IROps::OP_POPTWO);
        if (!SkippingPop) {
          switch (IROp->Op) {
          case IR::IROps::OP_BEGINBLOCK:
          case IR::IROps::OP_ENDBLOCK:
          case IR::IROps::OP_GUESTOPCODE:
          case IR::IROps::OP_INVALIDATEFLAGS:
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMTSO:
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_WASMLOADMEMTSO:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMTSO: break;
          case IR::IROps::OP_JUMP:
          case IR::IROps::OP_CONDJUMP:
          case IR::IROps::OP_EXITFUNCTION:
            #if defined(WAFEX_SNAPSHOT_COMPILER)
            if ((SystemImports.DirectFlatGuestMemory || memory_snapshot()) && !CheckTF) {
#else
            if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
#endif
              break;
            }
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          case IR::IROps::OP_LOADCONTEXT:
          case IR::IROps::OP_STORECONTEXT:
          case IR::IROps::OP_LOADCONTEXTPAIR:
          case IR::IROps::OP_STORECONTEXTPAIR:
          case IR::IROps::OP_LOADREGISTER:
          case IR::IROps::OP_STOREREGISTER:
          case IR::IROps::OP_SPILLREGISTER:
          case IR::IROps::OP_FILLREGISTER:
          case IR::IROps::OP_COPY:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_NZCVSELECTINCREMENT:
          case IR::IROps::OP_NZCVSELECTV:
          case IR::IROps::OP_STOREPF:
          case IR::IROps::OP_STOREAF:
          case IR::IROps::OP_CARRYINVERT:
          case IR::IROps::OP_LOADNZCV:
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_RMIFNZCV:
          case IR::IROps::OP_NZCVSELECT:
          case IR::IROps::OP_VMOV:
          case IR::IROps::OP_VECTORIMM:
          case IR::IROps::OP_VADD:
          case IR::IROps::OP_VSUB:
          case IR::IROps::OP_VMUL:
          case IR::IROps::OP_VAND:
          case IR::IROps::OP_VANDN:
          case IR::IROps::OP_VOR:
          case IR::IROps::OP_VORN:
          case IR::IROps::OP_VNOT:
          case IR::IROps::OP_VBSL:
          case IR::IROps::OP_VXOR:
          case IR::IROps::OP_VFADD:
          case IR::IROps::OP_VFSUB:
          case IR::IROps::OP_VFMUL:
          case IR::IROps::OP_VFDIV:
          case IR::IROps::OP_WASMVECTORFLOATMULADD:
          case IR::IROps::OP_VFSQRT:
          case IR::IROps::OP_VFABS:
          case IR::IROps::OP_VFNEG:
          case IR::IROps::OP_VFCOPYSIGN:
          case IR::IROps::OP_VEXTRACTTOGPR:
          case IR::IROps::OP_VCASTFROMGPR:
          case IR::IROps::OP_VDUPFROMGPR:
          case IR::IROps::OP_VINSGPR:
          case IR::IROps::OP_VINSELEMENT:
          case IR::IROps::OP_VDUPELEMENT:
          case IR::IROps::OP_VSIGNBITMASK:
          case IR::IROps::OP_VSTOFVECTORINSERT:
          case IR::IROps::OP_FLOAT_FROMGPR_S:
          case IR::IROps::OP_VLOADTWOGPRS:
          case IR::IROps::OP_VSXTL:
          case IR::IROps::OP_VSXTL2:
          case IR::IROps::OP_VUXTL:
          case IR::IROps::OP_VUXTL2:
          case IR::IROps::OP_VCMPEQ:
          case IR::IROps::OP_VCMPEQZ:
          case IR::IROps::OP_VCMPGTZ:
          case IR::IROps::OP_VCMPLTZ:
          case IR::IROps::OP_VCMPGT:
          case IR::IROps::OP_VUMIN:
          case IR::IROps::OP_VUMAX:
          case IR::IROps::OP_VSMIN:
          case IR::IROps::OP_VSMAX:
          case IR::IROps::OP_VADDP:
          case IR::IROps::OP_VUSHL:
          case IR::IROps::OP_VUSHR:
          case IR::IROps::OP_VSSHR:
          case IR::IROps::OP_VUSHRNI:
          case IR::IROps::OP_VUSHRNI2:
          case IR::IROps::OP_VUMULL:
          case IR::IROps::OP_VSMULL:
          case IR::IROps::OP_VUMULL2:
          case IR::IROps::OP_VSMULL2:
          case IR::IROps::OP_VNEG:
          case IR::IROps::OP_VABS:
          case IR::IROps::OP_VUSHRSWIDE:
          case IR::IROps::OP_VUSHLSWIDE:
          case IR::IROps::OP_VSSHRSWIDE:
          case IR::IROps::OP_VECTOR_STOF:
          case IR::IROps::OP_VECTOR_FTOS:
          case IR::IROps::OP_VECTOR_FTOZS:
          case IR::IROps::OP_VECTOR_F64TOI32:
          case IR::IROps::OP_FLOAT_FTOF:
          case IR::IROps::OP_VZIP:
          case IR::IROps::OP_VZIP2:
          case IR::IROps::OP_VUNZIP:
          case IR::IROps::OP_VUNZIP2:
          case IR::IROps::OP_VTRN:
          case IR::IROps::OP_VTRN2:
          case IR::IROps::OP_VREV32:
          case IR::IROps::OP_VREV64:
          case IR::IROps::OP_VTBL1:
          case IR::IROps::OP_VTBL2:
          case IR::IROps::OP_VTBX1:
          case IR::IROps::OP_VFADDSCALARINSERT:
          case IR::IROps::OP_VFSUBSCALARINSERT:
          case IR::IROps::OP_WASMFLOATMULADD:
          case IR::IROps::OP_VFMULSCALARINSERT:
          case IR::IROps::OP_VFDIVSCALARINSERT:
          case IR::IROps::OP_VFSQRTSCALARINSERT:
          case IR::IROps::OP_VFTOFSCALARINSERT:
          case IR::IROps::OP_VFTOISCALARINSERT:
            if (!CheckTF) {
              break;
            }
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          default:
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          }
        }
      }

      if (Context.VerifiedAlign16BaseKey != 0) {
        const auto Op = IROp->Op;
        const bool PreserveAlign =
          Op == IR::IROps::OP_VSTORENONTEMPORAL || Op == IR::IROps::OP_GUESTOPCODE ||
          Op == IR::IROps::OP_CONSTANT || Op == IR::IROps::OP_INLINECONSTANT ||
          Op == IR::IROps::OP_PREFETCH ||
          ((Op == IR::IROps::OP_ADD || Op == IR::IROps::OP_COPY) &&
           IR::PhysicalRegister(CodeNode).Raw != Context.VerifiedAlign16BaseKey);
        if (!PreserveAlign) {
          Context.VerifiedAlign16BaseKey = 0;
          Context.VerifiedAlign16BaseID = 0;
        }
      }

      if (Context.FlushedF32XmmMask != 0) {
        const auto Op = IROp->Op;
        switch (Op) {
        case IR::IROps::OP_VFADD:
        case IR::IROps::OP_VFSUB:
        case IR::IROps::OP_VFMUL:
        case IR::IROps::OP_VFDIV:
        case IR::IROps::OP_VFSQRT:
        case IR::IROps::OP_WASMVECTORFLOATMULADD:
          // Updated inside VectorFloatOps after reading input operand bits (dst==src safe).
          break;
        case IR::IROps::OP_GUESTOPCODE:
        case IR::IROps::OP_CONSTANT:
        case IR::IROps::OP_INLINECONSTANT:
        case IR::IROps::OP_PREFETCH:
        case IR::IROps::OP_STOREMEM:
        case IR::IROps::OP_STOREMEMTSO:
        case IR::IROps::OP_STOREMEMPAIR:
        case IR::IROps::OP_VSTORENONTEMPORAL:
          break;
        case IR::IROps::OP_VZIP:
        case IR::IROps::OP_VZIP2:
        case IR::IROps::OP_VUNZIP:
        case IR::IROps::OP_VUNZIP2:
        case IR::IROps::OP_VTRN:
        case IR::IROps::OP_VTRN2:
        case IR::IROps::OP_VREV64:
        case IR::IROps::OP_VEXTR: {
          // H3-w288: Propagate FlushedF32XmmMask across strictly 32-bit-aligned
          // pure lane-moving ops ONLY (never i8/i16 shuffles, never VRev32, and
          // never VAND/VOR/VXOR/VBSL which can manufacture f32 subnormals).
          auto IsFlushedArg = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
            if (W.IsInvalid()) return false;
            const IR::PhysicalRegister R = W.IsImmediate() ? IR::PhysicalRegister {W} : IR::PhysicalRegister {IR.GetNode(W)};
            const auto B = LoweringContext::FlushedF32XmmBit(R);
            return B.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *B)) != 0;
          };
          bool Preserve = false;
          const uint32_t ElemBytes = static_cast<uint8_t>(IROp->ElementSize);
          if (Op == IR::IROps::OP_VREV64) {
            Preserve = (ElemBytes == 4u) && IsFlushedArg(IROp->Args[0]);
          } else if (Op == IR::IROps::OP_VEXTR) {
            const auto* VExt = IR.GetOp<IR::IROp_VExtr>(CodeNode);
            const uint32_t Start = static_cast<uint32_t>(VExt->Index) * ElemBytes;
            Preserve = (ElemBytes == 4u || ElemBytes == 8u) && ((Start & 3u) == 0u) &&
                       IsFlushedArg(VExt->VectorLower) && IsFlushedArg(VExt->VectorUpper);
          } else {
            Preserve = (ElemBytes == 4u || ElemBytes == 8u) &&
                       IsFlushedArg(IROp->Args[0]) && IsFlushedArg(IROp->Args[1]);
          }
          if (const auto DstBit = LoweringContext::FlushedF32XmmBit(IR::PhysicalRegister {CodeNode})) {
            if (Preserve) {
              Context.FlushedF32XmmMask |= (UINT64_C(1) << *DstBit);
            } else {
              Context.FlushedF32XmmMask &= ~(UINT64_C(1) << *DstBit);
            }
          }
          break;
        }
        case IR::IROps::OP_THUNK:
        case IR::IROps::OP_SYSCALL:
        case IR::IROps::OP_WASMSYSCALL:
        case IR::IROps::OP_CALLBACKRETURN:
        case IR::IROps::OP_CONTEXTCLEAR:
        case IR::IROps::OP_STORECONTEXT:
        case IR::IROps::OP_STORECONTEXTPAIR:
        case IR::IROps::OP_STORECONTEXTINDEXED:
        case IR::IROps::OP_JUMP:
        case IR::IROps::OP_CONDJUMP:
        case IR::IROps::OP_EXITFUNCTION:
        case IR::IROps::OP_BREAK:
          Context.FlushedF32XmmMask = 0;
          break;
        default:
          if (IR::GetHasDest(Op) || Op == IR::IROps::OP_STOREREGISTER) {
            if (const auto Bit = LoweringContext::FlushedF32XmmBit(IR::PhysicalRegister {CodeNode})) {
              Context.FlushedF32XmmMask &= ~(UINT64_C(1) << *Bit);
            }
          }
          break;
        }
      }

      struct ColdEdgeReplayGuard {
        std::function<void()>& Slot;
        ~ColdEdgeReplayGuard() { Slot = nullptr; }
      } EdgeReplayGuard {Context.EmitColdEdgeFlagReplay};
#if defined(WAFEX_SNAPSHOT_COMPILER)
      auto EmitSubAssignFlagsReplayBody = [&]() {
        EmitSubAssignFlagsReplay(
          Function, LocalForRegister(DeferredTail->SubAssignDstReg),
          DeferredTail->SubAssignConst, DeferredTail->SubAssignWidth,
          DeferredTail->SubAssignHasPF, DeferredTail->SubAssignHasAF,
          DeferredTail->SubAssignPreserveCF, DeferredTail->SubAssignCarryInvert);
      };
      const uint8_t EdgeReplayMask = (CurOpIndex < ColdEdgeReplayMasks.size()) ? ColdEdgeReplayMasks[CurOpIndex] : 0;
      const uint32_t EdgeReplayBlockIndex =
        (ActiveMruLoadBlockIndex != UINT32_MAX) ? ActiveMruLoadBlockIndex : BlockIndex;
      if (DeferredTail && DeferredTail->IsSubAssign) {
        // Z2 W234: When SharedSubAssignReplay is active, ALL #PF exits share the
        // single replay block in SharedColdExit (0 bytes per load/store edge!).
        // Only #GP alignment checks (direct EmitGuestFaultExit) replay inline.
        if (!SharedSubAssignReplay.Active || IROp->Op == IR::IROps::OP_WASMCHECKALIGNMENT ||
            IROp->Op == IR::IROps::OP_VLOADNONTEMPORAL || IROp->Op == IR::IROps::OP_WASMVLOADNONTEMPORAL) {
          Context.EmitColdEdgeFlagReplay = [&]() {
            Function.LocalGet(WasmDeferredRetKindLocal);
            Function.I64Eqz();
            Function.I32Eqz();
            Function.If();
            EmitSubAssignFlagsReplayBody();
            Function.End();
          };
        }
      } else if (EdgeReplayMask != 0 && EdgeReplayBlockIndex < BlockColdEdgeFlagReplays.size() &&
                 BlockColdEdgeFlagReplays[EdgeReplayBlockIndex].has_value()) {
        const auto& Plan = *BlockColdEdgeFlagReplays[EdgeReplayBlockIndex];
        Context.EmitColdEdgeFlagReplay = [&]() {
          if (Plan.UseSubAssignInverse) {
            EmitSubAssignFlagsReplay(
              Function, Plan.InvDstLocal, Plan.InvConst, Plan.InvWidth,
              (EdgeReplayMask & FlagBit_PF) != 0,
              (EdgeReplayMask & FlagBit_AF) != 0,
              /*PreserveCF=*/false, Plan.InvCarryInvert);
            return;
          }
          const bool SavedCarry = Context.PendingCarryInvert;
          Context.PendingCarryInvert = false;
          EmitReplayMask(Plan.ReplayNodes, EdgeReplayMask, &Context.PendingCarryInvert);
          if (Context.PendingCarryInvert) {
            Function.LocalGet(WasmNZCVLocal);
            Function.I32Const(1 << 29);
            Function.I32Xor();
            Function.LocalSet(WasmNZCVLocal);
          }
          Context.PendingCarryInvert = SavedCarry;
        };
      }
#endif
      switch (IROp->Op) {
      case IR::IROps::OP_BEGINBLOCK:
      case IR::IROps::OP_ENDBLOCK:
      // InvalidateFlags is a pass-liveness marker with JITDispatchOverride=NoOp
      // in the shared IR contract. It marks selected flag values as undefined.
      case IR::IROps::OP_INVALIDATEFLAGS: break;
      case IR::IROps::OP_GUESTOPCODE: {
        const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(CodeNode);
        Require(Marker != nullptr, "Wasm64 GuestOpcode marker missing payload");
#if defined(WAFEX_SNAPSHOT_COMPILER)
        PendingMaskedLoadDstLocal.reset();
        PendingMaskedLoadHighNode = {};
#endif
        Context.CurrentGuestRIP = ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
        Context.PendingGuestRIP = true;
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (RepEntryFlagsBase != 0u) {
          if (snapshot_is_rep_cmps_scas_at(Context.CurrentGuestRIP)) {
            if (Context.CurrentGuestRIP != LastSnapshottedRepRIP) {
              constexpr uint32_t RepPFOff = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
              constexpr uint32_t RepAFOff = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
              if (Context.UsedRegisters.PF) {
                Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
              } else {
                Function.LocalGet(WasmStateParameter);
                Require(Function.I64Load32U(RepPFOff, 2), "Wasm64 REP insn entry PF");
              }
              Function.LocalSet(RepEntryFlagsBase);
              if (Context.UsedRegisters.AF) {
                Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
              } else {
                Function.LocalGet(WasmStateParameter);
                Require(Function.I64Load32U(RepAFOff, 2), "Wasm64 REP insn entry AF");
              }
              Function.LocalSet(RepEntryFlagsBase + 1u);
              Function.LocalGet(WasmNZCVLocal);
              if (snapshot_normalize_carry(snapshot_prefix(Context.CurrentGuestRIP))) {
                Function.I32Const(1 << 29);
                Function.I32Xor();
              }
              Function.LocalSet(RepEntryFlagsBase + 2u);
              LastSnapshottedRepRIP = Context.CurrentGuestRIP;
            }
            Wasm64::SetActiveRepEntryFlagsBase(RepEntryFlagsBase);
          } else {
            Wasm64::SetActiveRepEntryFlagsBase(0u);
          }
        }
#endif
        if (Context.CurrentBlockSeenMarker) {
          ++Context.CurrentBlockCompletedInsns;
        }
        Context.CurrentBlockSeenMarker = true;
        break;
      }
      case IR::IROps::OP_INLINECONSTANT:
      case IR::IROps::OP_INLINEENTRYPOINTOFFSET: break;
      case IR::IROps::OP_CONSTANT: Context.Op_Constant(CodeNode, IROp); break;
      case IR::IROps::OP_ENTRYPOINTOFFSET: Context.Op_EntrypointOffset(CodeNode, IROp); break;
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
        Context.ActiveFusedNZCVSelect =
          (CurOpIndex < FusedNZCVSelects.size() && FusedNZCVSelects[CurOpIndex].has_value())
            ? &*FusedNZCVSelects[CurOpIndex]
            : nullptr;
        Context.Op_ConditionalSelect(CodeNode, IROp);
        Context.ActiveFusedNZCVSelect = nullptr;
        break;
      case IR::IROps::OP_SELECT: Context.Op_ConditionalSelect(CodeNode, IROp); break;
      case IR::IROps::OP_NZCVSELECTV: EmitVectorConditionalSelect(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_CONDSUBNZCV: EmitConditionalFlags(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADREGISTER:
        if (IR.GetOp<IR::IROp_LoadRegister>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_LoadRegister(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_LOADPF:
      case IR::IROps::OP_LOADAF: Context.Op_LoadFlag(CodeNode, IROp); break;
      case IR::IROps::OP_STOREREGISTER:
        if (IR::PhysicalRegister(CodeNode).AsRegClass() == IR::RegClass::FPRFixed) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(CodeNode);
          const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
          Context.CurrentStoreValueDeadAfterOp =
            !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
            (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
          Context.Op_StoreRegister(CodeNode, IROp);
          Context.CurrentStoreValueDeadAfterOp = false;
        }
        break;
      case IR::IROps::OP_STOREPF:
      case IR::IROps::OP_STOREAF: EmitStoreFlag(CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: EmitContextPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXT:
        if (IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else if (CurOpIndex < ElideExtLoad.size() && ElideExtLoad[CurOpIndex] >= 0) {
          Function.SetLocalReadAlias(LocalForRegister(IR::PhysicalRegister(CodeNode)),
                                     WasmExtGPRLocalBase + static_cast<uint32_t>(ElideExtLoad[CurOpIndex]));
        } else {
          Context.Op_LoadContext(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_STORECONTEXT:
        if (IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else if (DeferredSyscallRipStoreIdx && CurOpIndex == *DeferredSyscallRipStoreIdx) {
          uint64_t RipVal = 0;
          if (Context.TryResolveConstantValue(IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Value, RipVal)) {
            Context.LastConstantRIP = RipVal;
            Context.DeferredSyscallRipStore = RipVal;
          } else {
            const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
            const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
            Context.CurrentStoreValueDeadAfterOp =
              !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
              (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
            Context.Op_StoreContext(CodeNode, IROp);
            Context.CurrentStoreValueDeadAfterOp = false;
          }
        } else {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
          Context.CurrentStoreValueDeadAfterOp =
            !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
            (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
          Context.Op_StoreContext(CodeNode, IROp);
          Context.CurrentStoreValueDeadAfterOp = false;
        }
        break;
      case IR::IROps::OP_LOADMEM:
        Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
        if (const auto* Load = IR.GetOp<IR::IROp_LoadMem>(CodeNode); Load->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          if (!CheckTF && Load->Class == IR::RegClass::GPR && CurOpIndex < LiveAfterGpr.size() &&
              Context.Span.Next >= Context.Span.Count) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Load->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Load->Offset);
            const bool MruAllow =
              !SuppressMruConsumeDead || CanConsumeDeadMruLoadAddr ||
              (InMruHotPostLoad && !Context.ActiveColdLoadFlagReplay.has_value() &&
               MAddr != 0 && (MruColdLiveIn & MAddr) == 0);
            if (MruAllow && MAddr != 0 && (MOff & MAddr) == 0 &&
                ((LiveAfterGpr[CurOpIndex] & MAddr) == 0 || TempGPRBit(IR::PhysicalRegister(CodeNode)) == MAddr)) {
              const IR::PhysicalRegister RAddr =
                Load->Addr.IsImmediate() ? IR::PhysicalRegister(Load->Addr) : IR::PhysicalRegister(IR.GetNode(Load->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
          Context.Op_LoadMem(CodeNode, IROp);
          Function.ClearConsumeDeadLocal();
        }
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_LOADMEMTSO:
        Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
        if (const auto* Load = IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode); Load->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          if (!CheckTF && Load->Class == IR::RegClass::GPR && CurOpIndex < LiveAfterGpr.size() &&
              Context.Span.Next >= Context.Span.Count) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Load->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Load->Offset);
            const bool MruAllow =
              !SuppressMruConsumeDead || CanConsumeDeadMruLoadAddr ||
              (InMruHotPostLoad && !Context.ActiveColdLoadFlagReplay.has_value() &&
               MAddr != 0 && (MruColdLiveIn & MAddr) == 0);
            if (MruAllow && MAddr != 0 && (MOff & MAddr) == 0 &&
                ((LiveAfterGpr[CurOpIndex] & MAddr) == 0 || TempGPRBit(IR::PhysicalRegister(CodeNode)) == MAddr)) {
              const IR::PhysicalRegister RAddr =
                Load->Addr.IsImmediate() ? IR::PhysicalRegister(Load->Addr) : IR::PhysicalRegister(IR.GetNode(Load->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
          Context.Op_LoadMem(CodeNode, IROp);
          Function.ClearConsumeDeadLocal();
        }
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_WASMLOADMEM:
        Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
        if (!CheckTF && CurOpIndex < LiveAfterGpr.size() && Context.Span.Next >= Context.Span.Count) {
          const auto* Load = IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode);
          if (Load->Class == IR::RegClass::GPR) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Load->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Load->Offset);
            const bool MruAllow =
              !SuppressMruConsumeDead ||
              (InMruHotPostLoad && !Context.ActiveColdLoadFlagReplay.has_value() &&
               MAddr != 0 && (MruColdLiveIn & MAddr) == 0);
            if (MruAllow && MAddr != 0 && (MOff & MAddr) == 0 &&
                ((LiveAfterGpr[CurOpIndex] & MAddr) == 0 || TempGPRBit(IR::PhysicalRegister(CodeNode)) == MAddr)) {
              const IR::PhysicalRegister RAddr =
                Load->Addr.IsImmediate() ? IR::PhysicalRegister(Load->Addr) : IR::PhysicalRegister(IR.GetNode(Load->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
        }
        Context.Op_LoadMem(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_WASMLOADMEMTSO:
        Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
#if defined(WAFEX_SNAPSHOT_COMPILER)
        // H1-w296: For a non-LOCK scalar GPR RMW inside a multiblock, validate
        // write permission (both pages if crossing 0xfff) BEFORE modifying any
        // register or flag. Fast path hits WriteMru/ProbeWriteSpan (zero calls,
        // zero +4160/+4168 stores). Cold path calls WafexMemoryLoad with
        // SnapshotReadForWrite=1 (ArmSmc=false so StoreMemTSO still commits and
        // triggers SharedSmcColdExit on dual-VA SMC code pages), immediately
        // clears SnapshotReadForWrite, and reports err_code|=2 on #PF.
        if (memory_snapshot() && !isolated_rmw() &&
            Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory &&
            Context.SystemImports->MemoryLoad.has_value() &&
            CurOpIndex < IsRmwPairedLoad.size() && IsRmwPairedLoad[CurOpIndex]) {
          if (RmwSavedFlagsBase != 0u) {
            // C1-w145: Snapshot exact pre-RMW PF/AF/NZCV BEFORE load/Dest write
            // (RA can reuse GuestAFRegister/GuestPFRegister as Dest, e.g. `inc [rdi]`).
            Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
            Function.LocalSet(RmwSavedFlagsBase);
            Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
            Function.LocalSet(RmwSavedFlagsBase + 1u);
            Function.LocalGet(WasmNZCVLocal);
            Function.LocalSet(RmwSavedFlagsBase + 2u);
          }
          const auto* Load = IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode);
          const IR::PhysicalRegister Dest(CodeNode);
          const uint32_t AccessBytes = static_cast<uint8_t>(IROp->Size);
          auto EmitLoadFromHostPtr = [&]() {
            switch (AccessBytes) {
            case 1: Require(Function.I64Load8U(0, 0), "RMW load8"); break;
            case 2: Require(Function.I64Load16U(0, 0), "RMW load16"); break;
            case 4: Require(Function.I64Load32U(0, 0), "RMW load32"); break;
            case 8: Require(Function.I64Load(0, 0), "RMW load64"); break;
            default: Require(false, "RMW load unsupported width"); break;
            }
          };
          auto EmitColdReadForWrite = [&]() {
            const uint32_t LoadImport = *Context.SystemImports->MemoryLoad;
            const uint32_t CompletedInsns =
              Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : snapshot_prefix(Context.CurrentGuestRIP);
            Function.LocalGet(WasmStateParameter);
            Function.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
            Require(Function.I64Store(SnapshotAccessPC), "RMW load AccessPC");
            Function.LocalGet(WasmStateParameter);
            Function.I64Const(static_cast<int64_t>(uint64_t{CompletedInsns} | (uint64_t{1} << 32)));
            Require(Function.I64Store(SnapshotCompleted), "RMW load Completed+ReadForWrite");
            Function.LocalGet(WasmMemFastAddrLocal);
            Function.LocalGet(WasmStateParameter);
            Function.I32Const(static_cast<int32_t>(AccessBytes));
            Context.CallImport(LoadImport);
            Function.LocalSet(WasmMemoryResultLocal);
            // Clear SnapshotReadForWrite immediately so subsequent loads never inherit it.
            Function.LocalGet(WasmStateParameter);
            Function.I32Const(0);
            Require(Function.I32Store(SnapshotReadForWrite), "clear RMW ReadForWrite");
            Function.LocalGet(WasmStateParameter);
            Require(Function.I32Load8U(SnapshotFaultFlag), "RMW load fault flag");
            Function.IfUnlikely();
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(WasmStateParameter);
              Require(Function.I32Load8U(SnapshotFaultError), "RMW load fault code");
              Function.I32Const(2);
              Function.I32Or();
              Require(Function.I32Store8(SnapshotFaultError), "RMW load fault write intent");
              // C1-w143 + C1-w145 fix: normalize carry polarity on Position>=1 RMW load #PF
              // (mirrors GuestMemoryOps.cpp EmitSnapshotFault before SharedColdExit/Materialize).
              if (snapshot_normalize_carry(snapshot_prefix(Context.CurrentGuestRIP))) {
                Function.LocalGet(WasmNZCVLocal);
                Function.I32Const(1 << 29);
                Function.I32Xor();
                Function.LocalSet(WasmNZCVLocal);
              }
              if (Context.SharedColdExitDepth != 0) {
                Function.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
                Function.LocalSet(WasmActiveGuestRIPLocal);
                Require(TryEmitSharedColdExit(Context, static_cast<WasmExitReason>(SnapshotTranslationMiss)),
                        "RMW load shared cold exit");
              } else {
                if (Context.HasLocalBudget) {
                  EmitFlushLocalBudget(Function);
                }
                EmitMaterializeGuestRegisters(Function, Context.DirtyRegisters);
                EmitPublishGuestRIP(Function);
                Function.I64Const(static_cast<int64_t>(SnapshotTranslationMiss));
                Function.Return();
              }
            Function.End();
            Function.LocalGet(WasmMemoryResultLocal);
            Function.LocalSet(LocalForRegister(Dest));
          };
          EmitMemoryAddress(Function, IR, Load->Addr, Load->Offset, Load->OffsetType, Load->OffsetScale, GuestEntry);
          Function.LocalSet(WasmMemFastAddrLocal);
          if (Context.HasMruPageCache && Context.FastMem != nullptr && Context.GuestAddressSize == IR::OpSize::i64Bit) {
            const uint32_t BaseLocal =
              (!Load->Addr.IsInvalid() && Load->Addr.IsImmediate())
                ? LocalForRegister(IR::PhysicalRegister(Load->Addr))
                : UINT32_MAX;
            // Z2 W374: ReadForWrite requires RW (Perms&3 == 3). WasmMruWrite* may hold a W-only
            // (Perms=2) page from a pure-store probe, so always validate via strict RW ProbeWriteSpan.
            const auto [WritePageLocal, WriteDeltaLocal] = Context.GetWriteMruLocals(BaseLocal);
            Function.LocalGet(WasmMemFastAddrLocal);
            Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
            Function.LocalGet(WasmPageCacheLocal);
            Function.LocalGet(WasmMemorySeqReadTagLocal);
            Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
            Function.LocalTee(WasmMemFastPtrLocal);
            Function.I64Eqz();
            Function.IfUnlikely();
              EmitColdReadForWrite();
            Function.Else();
              Function.LocalGet(WasmMemFastAddrLocal);
              Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
              Function.I64And();
              Function.LocalSet(WritePageLocal);
              Function.LocalGet(WasmMemFastPtrLocal);
              Function.LocalGet(WasmMemFastAddrLocal);
              Function.I64Sub();
              Function.LocalSet(WriteDeltaLocal);
              Context.InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
              Function.LocalGet(WasmMemFastPtrLocal);
              EmitLoadFromHostPtr();
              Function.LocalSet(LocalForRegister(Dest));
            Function.End();
          } else {
            EmitColdReadForWrite();
          }
          Context.HasLastSnapshotLocation = false;
          Context.ClearKnownGPRConstants();
          break;
        }
#endif
        if (!CheckTF && !SuppressMruConsumeDead && CurOpIndex < LiveAfterGpr.size() && Context.Span.Next >= Context.Span.Count) {
          const auto* Load = IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode);
          if (Load->Class == IR::RegClass::GPR) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Load->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Load->Offset);
            if (MAddr != 0 && (MOff & MAddr) == 0 &&
                ((LiveAfterGpr[CurOpIndex] & MAddr) == 0 || TempGPRBit(IR::PhysicalRegister(CodeNode)) == MAddr)) {
              const IR::PhysicalRegister RAddr =
                Load->Addr.IsImmediate() ? IR::PhysicalRegister(Load->Addr) : IR::PhysicalRegister(IR.GetNode(Load->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
        }
        Context.Op_LoadMem(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_LOADMEMPAIR:
      case IR::IROps::OP_STOREMEMPAIR:
#if defined(WAFEX_SNAPSHOT_COMPILER)
        for (const auto& Probe : SplitStoreProbes) {
          if (Probe.FirstStore == CodeNode) {
            EmitValue(Function, IR, Probe.Base, GuestEntry);
            if (Probe.MinOff != 0) {
              Function.I64Const(Probe.MinOff);
              Function.I64Add();
            }
            EmitWideStoreSpanPreProbe(Context, Probe.SpanWidth);
            break;
          }
        }
#endif
        Context.ActiveColdLoadFlagReplay = (IROp->Op == IR::IROps::OP_LOADMEMPAIR && CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
        EmitMemoryPair(Context, CodeNode, IROp);
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_STOREMEM:
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (Context.Span.Mode != Wasm64::LoweringContext::MemorySpan::EmitMode::Fast) {
          for (const auto& Probe : SplitStoreProbes) {
            if (Probe.FirstStore == CodeNode) {
              EmitValue(Function, IR, Probe.Base, GuestEntry);
              if (Probe.MinOff != 0) {
                Function.I64Const(Probe.MinOff);
                Function.I64Add();
              }
              EmitWideStoreSpanPreProbe(Context, Probe.SpanWidth);
              break;
            }
          }
        }
#endif
        Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
        if (const auto* Store = IR.GetOp<IR::IROp_StoreMem>(CodeNode); Store->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          if (!CheckTF && !SuppressMruConsumeDead && Store->Class == IR::RegClass::GPR && CurOpIndex < LiveAfterGpr.size() &&
              Context.Span.Next >= Context.Span.Count) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Store->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Store->Offset);
            const uint32_t MVal = TempGPRMaskForWrapper(IR, Store->Value);
            if (MAddr != 0 && (MOff & MAddr) == 0 && (MVal & MAddr) == 0 &&
                (LiveAfterGpr[CurOpIndex] & MAddr) == 0) {
              const IR::PhysicalRegister RAddr =
                Store->Addr.IsImmediate() ? IR::PhysicalRegister(Store->Addr) : IR::PhysicalRegister(IR.GetNode(Store->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
          Context.Op_StoreMem(CodeNode, IROp);
          Function.ClearConsumeDeadLocal();
        }
        Context.ActiveColdLoadFlagReplay.reset();
        break;
      case IR::IROps::OP_STOREMEMTSO:
        if (const auto* Store = IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode); Store->Class == IR::RegClass::FPR) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
          Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
#endif
          Context.Op_Vector(CodeNode, IROp);
#if defined(WAFEX_SNAPSHOT_COMPILER)
          Context.ActiveColdLoadFlagReplay.reset();
#endif
        } else {
          if (!CheckTF && !SuppressMruConsumeDead && Store->Class == IR::RegClass::GPR && CurOpIndex < LiveAfterGpr.size() &&
              Context.Span.Next >= Context.Span.Count) {
            const uint32_t MAddr = TempGPRMaskForWrapper(IR, Store->Addr);
            const uint32_t MOff = TempGPRMaskForWrapper(IR, Store->Offset);
            const uint32_t MVal = TempGPRMaskForWrapper(IR, Store->Value);
            if (MAddr != 0 && (MOff & MAddr) == 0 && (MVal & MAddr) == 0 &&
                (LiveAfterGpr[CurOpIndex] & MAddr) == 0) {
              const IR::PhysicalRegister RAddr =
                Store->Addr.IsImmediate() ? IR::PhysicalRegister(Store->Addr) : IR::PhysicalRegister(IR.GetNode(Store->Addr));
              Function.SetConsumeDeadLocal(LocalForRegister(RAddr));
            }
          }
#if defined(WAFEX_SNAPSHOT_COMPILER)
          const bool RestoreRmwFlags =
              (RmwSavedFlagsBase != 0u && CurOpIndex < IsRmwPairedStore.size() && IsRmwPairedStore[CurOpIndex]);
          if (RestoreRmwFlags) {
            Wasm64::SetActiveRmwSavedFlagsBase(RmwSavedFlagsBase);
          } else {
            Context.ActiveColdLoadFlagReplay = (CurOpIndex < ColdLoadFlagReplays.size()) ? ColdLoadFlagReplays[CurOpIndex] : std::nullopt;
          }
#endif
          Context.Op_StoreMem(CodeNode, IROp);
#if defined(WAFEX_SNAPSHOT_COMPILER)
          if (RestoreRmwFlags) {
            Wasm64::SetActiveRmwSavedFlagsBase(0u);
          } else {
            Context.ActiveColdLoadFlagReplay.reset();
          }
#endif
          Function.ClearConsumeDeadLocal();
        }
        break;
      case IR::IROps::OP_PREFETCH:
        // Wasm has no cache-hint equivalent. x86 PREFETCH is a nonfaulting hint
        // with no architectural result, so deliberately do not access Addr.
        break;
      case IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT: EmitIndexedVectorConstant(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VMOV:
      case IR::IROps::OP_VECTORIMM:
      case IR::IROps::OP_VXOR:
      case IR::IROps::OP_VADD:
      case IR::IROps::OP_VSUB:
      case IR::IROps::OP_VAND:
      case IR::IROps::OP_VANDN:
      case IR::IROps::OP_VOR:
      case IR::IROps::OP_VORN:
      case IR::IROps::OP_VNOT:
      case IR::IROps::OP_VBSL:
      case IR::IROps::OP_LOADNAMEDVECTORCONSTANT: Context.Op_Vector(CodeNode, IROp); break;
      case IR::IROps::OP_VEXTRACTTOGPR:
      case IR::IROps::OP_VCASTFROMGPR:
      case IR::IROps::OP_VDUPFROMGPR:
      case IR::IROps::OP_VINSGPR:
      case IR::IROps::OP_VINSELEMENT:
      case IR::IROps::OP_VDUPELEMENT:
      case IR::IROps::OP_WASMVEXTRACTTOGPR: Context.Op_VectorTransfer(CodeNode, IROp); break;
      case IR::IROps::OP_VSIGNBITMASK: {
        // H1-w295b: Fuse AVX2 vpmovmskb %ymm lowering (two i64/i128 OP_VSIGNBITMASK
        // results combined by i32 OP_ORLSHL) directly on the Wasm operand stack,
        // avoiding two i64.extend_i32_u / local.set / local.get / i32.wrap_i64
        // round-trips (8 Wasm ops per vpmovmskb %ymm).
        bool FusedPair = false;
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit &&
            CurOpIndex < LiveAfterGpr.size() && CurOpIndex + 2 < BlockOps.size()) {
          const auto* Op1 = IR.GetOp<IR::IROp_VSignBitMask>(CodeNode);
          const IR::PhysicalRegister Dest1(CodeNode);
          const uint32_t Bit1 = TempGPRBit(Dest1);
          auto IsValidHalfMask = [](const IR::IROp_VSignBitMask* M) noexcept {
            if (M == nullptr || M->Vector.IsInvalid() ||
                (M->VectorSize != IR::OpSize::i64Bit && M->VectorSize != IR::OpSize::i128Bit)) {
              return false;
            }
            const uint32_t Bytes = static_cast<uint8_t>(M->LaneSize);
            return (Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8) &&
                   Bytes * 8 <= IR::OpSizeAsBits(M->VectorSize);
          };
          auto SkipMetadata = [&](size_t Start) noexcept {
            size_t K = Start;
            while (K < BlockOps.size()) {
              const auto NOp = BlockOps[K].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                  NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                  (K < DeadFlagSkip.size() && DeadFlagSkip[K])) {
                ++K;
                continue;
              }
              break;
            }
            return K;
          };
          if (Bit1 != 0 && IsValidHalfMask(Op1)) {
            const size_t HiIdx = SkipMetadata(CurOpIndex + 1);
            if (HiIdx < BlockOps.size() &&
                BlockOps[HiIdx].second->Op == IR::IROps::OP_VSIGNBITMASK &&
                BlockOps[HiIdx].second->Size == IR::OpSize::i32Bit) {
              const IR::Ref HiNode = BlockOps[HiIdx].first;
              const auto* Op2 = IR.GetOp<IR::IROp_VSignBitMask>(HiNode);
              const IR::PhysicalRegister Dest2(HiNode);
              const uint32_t Bit2 = TempGPRBit(Dest2);
              if (Bit2 != 0 && Dest2 != Dest1 && IsValidHalfMask(Op2)) {
                const size_t OrIdx = SkipMetadata(HiIdx + 1);
                if (OrIdx < BlockOps.size() && OrIdx < LiveAfterGpr.size() &&
                    BlockOps[OrIdx].second->Op == IR::IROps::OP_ORLSHL &&
                    BlockOps[OrIdx].second->Size == IR::OpSize::i32Bit) {
                  const IR::Ref OrNode = BlockOps[OrIdx].first;
                  const auto* OrOp = IR.GetOp<IR::IROp_Orlshl>(OrNode);
                  const IR::PhysicalRegister OrDest(OrNode);
                  const auto S1 = PhysicalRegForValue(IR, OrOp->Src1);
                  const auto S2 = PhysicalRegForValue(IR, OrOp->Src2);
                  const bool Dest1Dead = OrDest == Dest1 || (LiveAfterGpr[OrIdx] & Bit1) == 0;
                  const bool Dest2Dead = OrDest == Dest2 || (LiveAfterGpr[OrIdx] & Bit2) == 0;
                  if (S1.has_value() && *S1 == Dest1 && S2.has_value() && *S2 == Dest2 &&
                      OrOp->BitShift < 32 && Dest1Dead && Dest2Dead &&
                      (OrDest.AsRegClass() == IR::RegClass::GPR ||
                       OrDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                    auto EmitRawBitmask = [&](const IR::IROp_VSignBitMask* M) {
                      const uint32_t SourceBits = IR::OpSizeAsBits(M->VectorSize);
                      const uint32_t Bytes = static_cast<uint8_t>(M->LaneSize);
                      const uint32_t LaneBits = Bytes * 8;
                      EmitFPRValue(Function, IR, M->Vector);
                      switch (Bytes) {
                      case 1: Function.I8x16Bitmask(); break;
                      case 2: Function.I16x8Bitmask(); break;
                      case 4: Function.I32x4Bitmask(); break;
                      case 8: Function.I64x2Bitmask(); break;
                      default: Require(false, "unreachable Wasm64 VSignBitMask lane size {}", Bytes); return;
                      }
                      if (M->VectorSize == IR::OpSize::i64Bit) {
                        const uint32_t LaneCount = SourceBits / LaneBits;
                        Function.I32Const(static_cast<int32_t>((uint32_t {1} << LaneCount) - 1));
                        Function.I32And();
                      }
                    };
                    EmitRawBitmask(Op1);
                    EmitRawBitmask(Op2);
                    if (OrOp->BitShift != 0) {
                      Function.I32Const(static_cast<int32_t>(OrOp->BitShift));
                      Function.I32Shl();
                    }
                    Function.I32Or();
                    Function.I64ExtendI32U();
                    Function.LocalSet(LocalForRegister(OrDest));
                    if (DeadFlagSkip.size() <= OrIdx) {
                      DeadFlagSkip.resize(OrIdx + 1, 0);
                    }
                    DeadFlagSkip[HiIdx] = 1;
                    DeadFlagSkip[OrIdx] = 1;
                    Context.ClearKnownGPRConstants();
                    FusedPair = true;
                  }
                }
              }
            }
          }
        }
        if (!FusedPair) {
          EmitVectorBitMask(Context, CodeNode, IROp);
        }
        break;
      }
      case IR::IROps::OP_VSTOFVECTORINSERT: EmitVectorIntegerInsert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_FROMGPR_S: EmitScalarIntegerToFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADTWOGPRS: EmitVectorFromGPR(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VRSHRN:
      case IR::IROps::OP_VRSHRNPAIR: EmitVectorRoundedNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFTOISCALARINSERT: EmitScalarFloatRound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOS:
      case IR::IROps::OP_VECTOR_FTOZS:
      case IR::IROps::OP_VECTOR_F64TOI32: EmitVectorFloatInteger(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSXTL:
      case IR::IROps::OP_VSXTL2:
      case IR::IROps::OP_VUXTL:
      case IR::IROps::OP_VUXTL2: EmitVectorWiden(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSTORENONTEMPORAL: {
        std::array<IR::Ref, 4> RunConsumed {};
        if (const uint32_t RunCount = TryEmitVectorNonTemporalRun(Context, CodeNode, IROp, RunConsumed); RunCount >= 2) {
          CoalescedNTConsumed = RunConsumed;
          CoalescedNTCount = RunCount;
        } else {
          EmitVectorNonTemporal(Context, CodeNode, IROp);
        }
        break;
      }
      case IR::IROps::OP_VSTORENONTEMPORALPAIR: EmitVectorNonTemporal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VCMPEQ:
      case IR::IROps::OP_VCMPEQZ:
      case IR::IROps::OP_VCMPGTZ:
      case IR::IROps::OP_VCMPLTZ:
      case IR::IROps::OP_VCMPGT: EmitVectorCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUMIN:
      case IR::IROps::OP_VUMAX:
      case IR::IROps::OP_VSMIN:
      case IR::IROps::OP_VSMAX: EmitVectorMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVPMULHRSW:
      case IR::IROps::OP_VMUL: EmitVectorMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VADDP: EmitVectorPairwise(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUABDL:
      case IR::IROps::OP_VUABDL2: EmitVectorAbsoluteDifference(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHL:
      case IR::IROps::OP_VUSHR:
      case IR::IROps::OP_VSSHR: EmitVectorVariableShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHRNI:
      case IR::IROps::OP_VUSHRNI2: EmitVectorNarrowShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUMULL:
      case IR::IROps::OP_VSMULL:
      case IR::IROps::OP_VUMULL2:
      case IR::IROps::OP_VSMULL2: EmitVectorWidenMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VURAVG: EmitVectorAverage(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSMULH:
      case IR::IROps::OP_VUMULH: EmitVectorMultiplyHigh(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VNEG:
      case IR::IROps::OP_VABS: EmitVectorUnary(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUQADD:
      case IR::IROps::OP_VUQSUB:
      case IR::IROps::OP_WASMVHORIZONTALSATWORD:
      case IR::IROps::OP_VSQADD:
      case IR::IROps::OP_VSQSUB: EmitVectorSaturating(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSQXTN:
      case IR::IROps::OP_VSQXTNPAIR:
      case IR::IROps::OP_VSQXTUNPAIR:
      case IR::IROps::OP_VUQXTNPAIR: EmitVectorNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSADDLP:
      case IR::IROps::OP_VSADALP:
      case IR::IROps::OP_VUADALP: EmitVectorPairwiseLong(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHRSWIDE:
      case IR::IROps::OP_VUSHLSWIDE:
      case IR::IROps::OP_VSSHRSWIDE: EmitVectorScalarShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VALIDATECODEBYTES: EmitValidateCodeBytes(Context, CodeNode, IROp); break;
      case IR::IROps::OP_THREADREMOVECODEENTRY:
        Require(SystemImports.InvalidateCode.has_value(), "Wasm64 code invalidation requires its runtime import");
        EmitThreadRemoveCodeEntry(Context, CodeNode, IROp, *SystemImports.InvalidateCode);
        break;
      case IR::IROps::OP_VFADDSCALARINSERT:
      case IR::IROps::OP_VFSUBSCALARINSERT:
      case IR::IROps::OP_VFMULSCALARINSERT:
      case IR::IROps::OP_VFSQRTSCALARINSERT:
      case IR::IROps::OP_VFTOFSCALARINSERT:
      case IR::IROps::OP_VFDIVSCALARINSERT: EmitScalarFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMFLOATMULADD: EmitWasmFloatMulAdd(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFADD:
      case IR::IROps::OP_VFSUB:
      case IR::IROps::OP_VFMUL:
      case IR::IROps::OP_VFSQRT:
      case IR::IROps::OP_VFDIV: EmitVectorFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVECTORFLOATMULADD: EmitWasmVectorFloatMulAdd(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFABS:
      case IR::IROps::OP_VFNEG:
      case IR::IROps::OP_VFCOPYSIGN: EmitVectorFloatSign(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFRECP:
      case IR::IROps::OP_VFRSQRT:
      case IR::IROps::OP_VFRECPPRECISION:
      case IR::IROps::OP_VFRSQRTPRECISION: EmitVectorFloatReciprocal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFRECPSCALARINSERT:
      case IR::IROps::OP_VFRSQRTSCALARINSERT: EmitScalarFloatReciprocal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FCMP:
      case IR::IROps::OP_AXFLAG:
        EmitFloatCondition(Context, CodeNode, IROp);
        Context.PendingCarryInvert = false;
        break;
      case IR::IROps::OP_FORMCONTEXTADDRESS: Context.Op_FormContextAddress(CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED: EmitContextIndexed(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CONTEXTCLEAR: EmitContextClear(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80ADD:
      case IR::IROps::OP_F80SUB:
      case IR::IROps::OP_F80MUL:
      case IR::IROps::OP_F80DIV:
      case IR::IROps::OP_F80SCALE:
      case IR::IROps::OP_F80FYL2X:
      case IR::IROps::OP_F80FYL2XP1:
      case IR::IROps::OP_F80ATAN:
      case IR::IROps::OP_F80FPREM:
      case IR::IROps::OP_F80FPREM1:
      case IR::IROps::OP_F80CVT:
      case IR::IROps::OP_F80CVTTO:
      case IR::IROps::OP_WASMX87LOADNARROW: EmitSoftFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80CVTTOINT:
      case IR::IROps::OP_F80CVTINT: EmitSoftFloatInteger(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80SQRT:
      case IR::IROps::OP_F80XTRACT_EXP:
      case IR::IROps::OP_F80XTRACT_SIG:
      case IR::IROps::OP_WASMX87EXTRACT:
      case IR::IROps::OP_WASMX87REMAINDER:
      case IR::IROps::OP_WASMX87EXAMINE:
      case IR::IROps::OP_WASMX87WAIT:
      case IR::IROps::OP_WASMX87INTEGERSTORE:
      case IR::IROps::OP_WASMX87SQRT:
      case IR::IROps::OP_WASMX87BINARYSTACK:
      case IR::IROps::OP_WASMX87TRIG:
      case IR::IROps::OP_F80F2XM1:
      case IR::IROps::OP_F80SIN:
      case IR::IROps::OP_F80COS:
      case IR::IROps::OP_F80SINCOS:
      case IR::IROps::OP_F80TAN:
      case IR::IROps::OP_F80BCDLOAD:
      case IR::IROps::OP_F80BCDSTORE:
      case IR::IROps::OP_F80ROUND: EmitSoftFloatUnary(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80CMP: EmitSoftFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F64SIN:
      case IR::IROps::OP_F64COS:
      case IR::IROps::OP_F64TAN:
      case IR::IROps::OP_F64F2XM1:
      case IR::IROps::OP_F64ATAN:
      case IR::IROps::OP_F64FPREM:
      case IR::IROps::OP_F64FPREM1:
      case IR::IROps::OP_F64SCALE:
      case IR::IROps::OP_F64FYL2X:
      case IR::IROps::OP_F64FYL2XP1:
      case IR::IROps::OP_F64SINCOS: EmitReducedFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_BREAK: {
        const auto* BreakOp = IR.GetOp<IR::IROp_Break>(CodeNode);
        Require(BreakOp != nullptr, "Wasm64 Break op missing payload");
        EmitGuestFaultExit(Context, BreakOp->Reason, false, BreakOp->FaultAddress);
        Context.SawTerminator = true;
        break;
      }
      case IR::IROps::OP_VLOADVECTORELEMENT:
      case IR::IROps::OP_WASMVLOADVECTORELEMENT:
      case IR::IROps::OP_WASMVLOADCONTEXTELEMENT:
      case IR::IROps::OP_VSTOREVECTORELEMENT: EmitVectorMemoryElement(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VBROADCASTFROMMEM:
      case IR::IROps::OP_WASMVBROADCASTFROMMEM: EmitVectorBroadcast(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADNONTEMPORAL: EmitVectorMemoryTransfer(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVLOADNONTEMPORAL: EmitWasmVLoadNonTemporal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKALIGNMENT:
        if (Context.Span.Mode != Wasm64::LoweringContext::MemorySpan::EmitMode::Fast ||
            !Context.Span.IsElidedAlignNode(CodeNode)) {
          EmitWasmAlignmentCheck(Context, CodeNode, IROp);
        }
#if defined(WAFEX_SNAPSHOT_COMPILER)
        for (const auto& XProbe : XSaveEntryProbes) {
          if (XProbe.AfterNode && XProbe.TriggerNode == CodeNode) {
            EmitValue(Function, IR, XProbe.BaseAddr, GuestEntry);
            EmitWideStoreSpanPreProbe(Context, XProbe.StaticSpan);
            break;
          }
        }
#endif
        break;
      case IR::IROps::OP_VLOADVECTORMASKED:
      case IR::IROps::OP_WASMLOADVECTORMASKED: {
#if defined(WAFEX_SNAPSHOT_COMPILER)
        bool DeferLow = false;
        IR::Ref PairHigh {};
        for (const auto& Pair : MaskedLoadPairs) {
          if (Pair.LowLoad == CodeNode) {
            DeferLow = true;
            PairHigh = Pair.HighLoad;
            break;
          }
        }
        if (DeferLow) {
          std::optional<uint32_t> DeferredDst;
          EmitVectorMaskedMemory(Context, CodeNode, IROp, true, &DeferredDst);
          if (DeferredDst.has_value()) {
            PendingMaskedLoadDstLocal = DeferredDst;
            PendingMaskedLoadHighNode = PairHigh;
          }
        } else {
          EmitVectorMaskedMemory(Context, CodeNode, IROp);
          if (PendingMaskedLoadDstLocal.has_value() && PendingMaskedLoadHighNode == CodeNode) {
            Function.LocalGet(WasmSecondaryVectorLocal);
            Function.LocalSet(*PendingMaskedLoadDstLocal);
            PendingMaskedLoadDstLocal.reset();
            PendingMaskedLoadHighNode = {};
          }
        }
#else
        EmitVectorMaskedMemory(Context, CodeNode, IROp);
#endif
        break;
      }
      case IR::IROps::OP_VSTOREVECTORMASKED: {
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (EnableMaskedStorePreProbe) {
          bool IsPairedHigh = false;
          for (const auto HighNode : MaskedStorePairedHighs) {
            if (HighNode == CodeNode) {
              IsPairedHigh = true;
              break;
            }
          }
          if (!IsPairedHigh) {
            const WasmMaskedStorePairInfo* PairPtr = nullptr;
            for (const auto& Pair : MaskedStorePairs) {
              if (Pair.LowStore == CodeNode) {
                PairPtr = &Pair;
                break;
              }
            }
            EmitVectorMaskedStoreProbeReset(Context);
            EmitVectorMaskedStoreProbeAccum(Context, CodeNode, IROp);
            if (PairPtr != nullptr) {
              EmitVectorMaskedStoreProbeAccum(Context, PairPtr->HighStore, PairPtr->HighOp);
            }
            EmitVectorMaskedStoreProbeCheck(Context);
          }
        }
#endif
        EmitVectorMaskedMemory(Context, CodeNode, IROp);
        break;
      }
      case IR::IROps::OP_VLOADVECTORGATHERMASKED:
      case IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS:
      case IR::IROps::OP_WASMGATHERBEGIN:
      case IR::IROps::OP_WASMGATHEREND:
      case IR::IROps::OP_WASMVLOADVECTORGATHERMASKED:
      case IR::IROps::OP_WASMVLOADVECTORGATHERMASKEDQPS: EmitVectorGather(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFADDP:
      case IR::IROps::OP_VFADDV: EmitVectorFloatReduction(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOI: EmitVectorFloatRound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKXSTATE: EmitXStateValidation(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKX87PENDINGINVALID: EmitX87PendingInvalidCheck(Context, CodeNode); break;
      case IR::IROps::OP_GETROUNDINGMODE:
      case IR::IROps::OP_PUSHROUNDINGMODE:
      case IR::IROps::OP_POPROUNDINGMODE:
      case IR::IROps::OP_WASMCHECKMXCSR:
      case IR::IROps::OP_SETROUNDINGMODE: EmitRoundingState(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMIN:
      case IR::IROps::OP_VFMAX: EmitVectorFloatMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMINSCALARINSERT:
      case IR::IROps::OP_VFMAXSCALARINSERT: EmitScalarFloatMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCMPSCALARINSERT: EmitScalarFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCMPEQ:
      case IR::IROps::OP_VFCMPNEQ:
      case IR::IROps::OP_VFCMPLT:
      case IR::IROps::OP_VFCMPGT:
      case IR::IROps::OP_VFCMPLE:
      case IR::IROps::OP_VFCMPORD:
      case IR::IROps::OP_VFCMPUNO: EmitVectorFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSTOFGPRINSERT: EmitIntegerFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_TOGPR_S:
      case IR::IROps::OP_FLOAT_TOGPR_ZS: EmitFloatIntegerConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_STOF: EmitVectorIntegerFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOF: EmitVectorFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMFTOHALF: EmitVectorHalfNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_FTOF: EmitScalarFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMLA:
      case IR::IROps::OP_VFMLS:
      case IR::IROps::OP_VFNMLA:
      case IR::IROps::OP_VFNMLS:
      case IR::IROps::OP_VFMLASCALARINSERT:
      case IR::IROps::OP_VFMLSSCALARINSERT:
      case IR::IROps::OP_VFNMLASCALARINSERT:
      case IR::IROps::OP_VFNMLSSCALARINSERT: EmitFusedFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHLI:
      case IR::IROps::OP_VUSHRI:
      case IR::IROps::OP_VSSHRI: EmitVectorShiftImmediate(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VPOPCOUNT:
      case IR::IROps::OP_VADDV:
      case IR::IROps::OP_VUMINV:
      case IR::IROps::OP_VUMAXV: EmitVectorReduction(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VZIP:
      case IR::IROps::OP_VZIP2:
      case IR::IROps::OP_VUNZIP:
      case IR::IROps::OP_VUNZIP2:
      case IR::IROps::OP_VTRN:
      case IR::IROps::OP_VTRN2:
      case IR::IROps::OP_VREV32:
      case IR::IROps::OP_VREV64:
      case IR::IROps::OP_VEXTR:
      case IR::IROps::OP_WASMVPSHUFB:
      case IR::IROps::OP_VTBL1:
      case IR::IROps::OP_VTBL2:
      case IR::IROps::OP_VTBX1: EmitVectorShuffle(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CPUID:
      case IR::IROps::OP_CYCLECOUNTER:
      case IR::IROps::OP_XGETBV: Context.Op_SystemInfo(CodeNode, IROp); break;
      case IR::IROps::OP_PROCESSORID: EmitProcessorInfo(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMLOADSEGMENTDESCRIPTOR: EmitSegmentDescriptor(Context, CodeNode, IROp); break;
      case IR::IROps::OP_TELEMETRYSETVALUE: EmitTelemetrySetValue(Context, CodeNode, IROp); break;
      case IR::IROps::OP_RDRAND: EmitRandom(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADNZCV: Context.Op_LoadConditionFlags(CodeNode, IROp); break;
      case IR::IROps::OP_STORENZCV:
        Context.Op_StoreConditionFlags(CodeNode, IROp);
        Context.PendingCarryInvert = false;
        break;
      case IR::IROps::OP_LOADDF: Context.Op_LoadDirectionFlag(CodeNode, IROp); break;
      case IR::IROps::OP_THUNK: Context.Op_Thunk(CodeNode, IROp); break;
      case IR::IROps::OP_JUMP: Context.Op_Jump(CodeNode, IROp); break;
      case IR::IROps::OP_CONDJUMP:
        if (DeferredTail && CurOpIndex == DeferredTail->CondJumpIdx) {
          Require(Context.Span.Next == Context.Span.Count, "Wasm64 deferred self-loop cannot span across loop exit");
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (DeferredTail->IsSubAssign) {
            const uint32_t DstLocal = LocalForRegister(DeferredTail->SubAssignDstReg);
            const uint64_t C = DeferredTail->SubAssignConst;
            const bool InvertCond = (Jump->FalseBlock.ID().Value == Block.NodeID.Value);
            const auto Cond = DeferredTail->EffectiveCond;
            bool EqzInvertedExit = false;
            if (Cond == IR::CondClass::UGE || Cond == IR::CondClass::ULT) {
              // rdx_old >= C  <=>  (rdx_old - C) < (2^64 - C)   (1 compare, 0 adds!)
              Function.LocalGet(DstLocal);
              Function.I64Const(std::bit_cast<int64_t>(0ull - C));
              if ((Cond == IR::CondClass::UGE) != InvertCond) {
                Function.I64LtU();
              } else {
                Function.I64GeU();
              }
            } else if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ) {
              // Z3-w262: exact mod-2^64 identity: (Dst + C) == C <=> Dst == 0.
              Function.LocalGet(DstLocal);
              if ((Cond == IR::CondClass::EQ) != InvertCond) {
                Function.I64Eqz();
              } else if (ExactInsnBudgetMode && ZeroCallMruDeferHotPass) {
                // Z3-w284: Flip `dec; jne` to `i64.eqz` + cold exit branch (drops
                // `i64.const 0; i64.ne` -> -1 op/hop in dec32_fixedc/ring16/ring512,
                // preserves Z3-w280 local.tee fold, and removes nested `else`).
                Function.I64Eqz();
                EqzInvertedExit = true;
              } else {
                Function.I64Const(0);
                Function.I64Ne();
              }
            } else {
              // General condition on reconstructed rdx_old = rdx_new + C vs C
              Function.LocalGet(DstLocal);
              Function.I64Const(static_cast<int64_t>(C));
              Function.I64Add();
              Function.I64Const(static_cast<int64_t>(C));
              switch (Cond) {
              case IR::CondClass::EQ: Function.I64Eq(); break;
              case IR::CondClass::NEQ: Function.I64Ne(); break;
              case IR::CondClass::UGT: Function.I64GtU(); break;
              case IR::CondClass::ULE: Function.I64LeU(); break;
              case IR::CondClass::SGE: Function.I64GeS(); break;
              case IR::CondClass::SLT: Function.I64LtS(); break;
              case IR::CondClass::SGT: Function.I64GtS(); break;
              case IR::CondClass::SLE: Function.I64LeS(); break;
              case IR::CondClass::MI:
                Function.I64Sub();
                Function.I64Const(0);
                Function.I64LtS();
                break;
              case IR::CondClass::PL:
                Function.I64Sub();
                Function.I64Const(0);
                Function.I64GeS();
                break;
              default:
                Require(false, "Wasm64 unexpected SubAssign self-loop cond");
              }
              if (InvertCond) {
                Function.I32Eqz();
              }
            }
            if (EqzInvertedExit) {
              constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
              Function.IfUnlikely();
              EmitChargeCurrentBlockBudget(Context);
              Function.I64Const(0);
              Function.LocalSet(WasmMemoryResultLocal);
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 Z3-w284 deferred hot loop exit");
              Function.End();
              EmitChargeCurrentBlockBudget(Context);
              const uint32_t LoopNeed = BlockGuestInsnCount[BlockIndex] > 0 ? BlockGuestInsnCount[BlockIndex] : 1u;
              if (HasLocalBudget) {
                Function.LocalGet(WasmBudgetLocal);
              } else {
                Function.LocalGet(WasmStateParameter);
                Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at self-loop backedge");
              }
              Function.I64Const(static_cast<int64_t>(LoopNeed));
              Function.I64LtU();
              Function.IfUnlikely();
              Function.I64Const(1);
              Function.LocalSet(WasmMemoryResultLocal);
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 Z3-w284 deferred hot budget exit");
              Function.End();
              Require(Function.Br(Function.CurrentControlDepth() - SelfLoopDepth),
                      "Wasm64 could not branch to the deferred self-loop header");
              Context.SawTerminator = true;
              break;
            }
          } else {
            IR::IROp_CondJump Synthetic = *Jump;
            Synthetic.FromNZCV = false;
            Synthetic.CompareSize = DeferredTail->CompareSize;
            Synthetic.Cmp1 = DeferredTail->Cmp1;
            Synthetic.Cmp2 = DeferredTail->Cmp2;
            Synthetic.Cond = DeferredTail->EffectiveCond;
            EmitCondJumpCondition(Function, IR, &Synthetic, GuestEntry, Jump->FalseBlock.ID().Value == Block.NodeID.Value, true);
          }
          Function.IfLikely();
          constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
          if (ExactInsnBudgetMode) {
            EmitChargeCurrentBlockBudget(Context);
            const uint32_t LoopNeed = BlockGuestInsnCount[BlockIndex] > 0 ? BlockGuestInsnCount[BlockIndex] : 1u;
            if (HasLocalBudget) {
              Function.LocalGet(WasmBudgetLocal);
            } else {
              Function.LocalGet(WasmStateParameter);
              Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at self-loop backedge");
            }
            Function.I64Const(static_cast<int64_t>(LoopNeed));
            Function.I64LtU();
            Function.IfUnlikely();
            Function.I64Const(1);
            Function.LocalSet(WasmMemoryResultLocal);
            if (ZeroCallMruDeferHotPass) {
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 H2-w295 deferred hot budget exit");
            }
            Function.Else();
            Require(Function.Br(Function.CurrentControlDepth() - SelfLoopDepth),
                    "Wasm64 could not branch to the deferred self-loop header");
            Function.End();
            Function.Else();
            EmitChargeCurrentBlockBudget(Context);
            Function.I64Const(0);
            Function.LocalSet(WasmMemoryResultLocal);
            if (ZeroCallMruDeferHotPass) {
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 H2-w295 deferred hot loop exit");
            }
            Function.End();
          } else {
            if (HasLocalBudget) {
              Function.LocalGet(WasmBudgetLocal);
              Function.I64Eqz();
            } else {
              Function.LocalGet(WasmStateParameter);
              Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at self-loop backedge");
              Function.LocalTee(WasmScratchLocal0);
              Function.I64Eqz();
            }
            Function.IfUnlikely();
            Function.I64Const(1);
            Function.LocalSet(WasmMemoryResultLocal);
            if (ZeroCallMruDeferHotPass) {
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 H2-w295 deferred hot budget exit");
            }
            Function.Else();
            if (HasLocalBudget) {
              Function.LocalGet(WasmBudgetLocal);
              Function.I64Const(1);
              Function.I64Sub();
              Function.LocalSet(WasmBudgetLocal);
            } else {
              Function.LocalGet(WasmStateParameter);
              Function.LocalGet(WasmScratchLocal0);
              Function.I64Const(1);
              Function.I64Sub();
              Require(Function.I64Store32(BudgetOffset), "Wasm64 could not decrement cooperative dispatch budget at self-loop backedge");
            }
            Require(Function.Br(Function.CurrentControlDepth() - SelfLoopDepth),
                    "Wasm64 could not branch to the deferred self-loop header");
            Function.End();
            Function.Else();
            Function.I64Const(0);
            Function.LocalSet(WasmMemoryResultLocal);
            if (ZeroCallMruDeferHotPass) {
              Require(Function.Br(Function.CurrentControlDepth() - ZeroCallMruDeferExitDepth),
                      "Wasm64 H2-w295 deferred hot loop exit");
            }
            Function.End();
          }

          if (ZeroCallMruDeferHotPass) {
            Context.SawTerminator = true;
            break;
          }
          // Close Function.Loop() so the single flag-materialization epilogue sits outside the loop.
          Function.End();
          if (ZeroCallMruDeferExitDepth != 0) {
            Function.End(); // $after_miss
            ZeroCallMruDeferExitDepth = 0;
          }
          DeferredLoopClosed = true;

          EmitDeferredSelfLoopExitEpilogue();
        } else if (IROp == SelfLoopBranch) {
          // H2 W212 / H1-w239e: charge exact BB guest insns before non-deferred
          // self-loop back-edge/fallthrough (e.g. cmovcc diamond loops).
          EmitChargeCurrentBlockBudget(Context);
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          EmitCondJumpCondition(Function, IR, Jump, GuestEntry, false, true);
          if (Jump->FalseBlock.ID().Value == Block.NodeID.Value) {
            Function.I32Eqz();
          }
          Require(Function.BrIf(0), "Wasm64 could not branch to the current guest loop header");
          Context.SawTerminator = true;
        } else if (DeferredCondTail && CurOpIndex == DeferredCondTail->CondJumpIdx) {
          EmitCondJumpFromLocal(Context, CodeNode, WasmDeferredCondBoolLocal, true);
        } else {
          Context.Op_CondJump(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_SYSCALL:
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Context.EmitRegionDeferredExtRetFlagsReplay();
        }
        Context.Op_Syscall(CodeNode, IROp);
        break;
      case IR::IROps::OP_CALLBACKRETURN:
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Context.EmitRegionDeferredExtRetFlagsReplay();
        }
        EmitCallbackReturn(Context, CodeNode, IROp);
        break;
      case IR::IROps::OP_COPY: Context.Op_Copy(CodeNode, IROp); break;
      case IR::IROps::OP_RMWHANDLE: EmitRMWHandle(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ADD: {
        // Z3-w280: Skip pure GPR OP_ADD whose destination temp GPR is strictly dead
        // (eliminates dead `rdi + 48` inside glibc __memchr_sse2 span fast+slow paths).
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const uint32_t DestBit = TempGPRBit(IR::PhysicalRegister(CodeNode));
          if (DestBit != 0 && (LiveAfterGpr[CurOpIndex] & DestBit) == 0) {
            break;
          }
        }

        auto TryFuseI32BinOpPair = [&](size_t ProducerIdx, IR::Ref ProducerNode, IR::IROps ProducerOp,
                                       IR::OrderedNodeWrapper PSrc1, IR::OrderedNodeWrapper PSrc2) -> bool {
          if (CheckTF || ProducerIdx + 1 >= BlockOps.size() || PSrc1.IsInvalid() || PSrc2.IsInvalid()) {
            return false;
          }
          const IR::PhysicalRegister PDest(ProducerNode);
          if (PDest.AsRegClass() != IR::RegClass::GPR && PDest.AsRegClass() != IR::RegClass::GPRFixed) {
            return false;
          }
          size_t NextIdx = ProducerIdx + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx >= BlockOps.size()) {
            return false;
          }
          if ((DeferredTail && (NextIdx == DeferredTail->CondJumpIdx || DeferredTail->ShouldSkip(NextIdx))) ||
              (DeferredCondTail && (NextIdx == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(NextIdx))) ||
              (DeferredReturnFlags && (NextIdx == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(NextIdx)))) {
            return false;
          }
          const auto* NextHdr = BlockOps[NextIdx].second;
          const auto NOp = NextHdr->Op;
          if (NextHdr->Size != IR::OpSize::i32Bit ||
              (NOp != IR::IROps::OP_ADD && NOp != IR::IROps::OP_SUB &&
               NOp != IR::IROps::OP_AND && NOp != IR::IROps::OP_OR && NOp != IR::IROps::OP_XOR)) {
            return false;
          }
          const IR::Ref NextNode = BlockOps[NextIdx].first;
          const auto* NextBin = IR.GetOp<IR::IROp_Add>(NextNode);
          if (NextBin->Src1.IsInvalid() || NextBin->Src2.IsInvalid()) {
            return false;
          }
          const IR::PhysicalRegister NextDest(NextNode);
          if (NextDest.AsRegClass() != IR::RegClass::GPR && NextDest.AsRegClass() != IR::RegClass::GPRFixed) {
            return false;
          }
          const auto B1 = PhysicalRegForValue(IR, NextBin->Src1);
          const auto B2 = PhysicalRegForValue(IR, NextBin->Src2);
          const bool PIsLeft = B1.has_value() && *B1 == PDest && (!B2.has_value() || *B2 != PDest);
          const bool PIsRight = B2.has_value() && *B2 == PDest && (!B1.has_value() || *B1 != PDest);
          if (!PIsLeft && !PIsRight) {
            return false;
          }
          const uint32_t PDestBit = TempGPRBit(PDest);
          const bool DestDeadAfter =
            PDest == NextDest ||
            (PDestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & PDestBit) == 0);
          if (!DestDeadAfter) {
            return false;
          }
          const IR::OrderedNodeWrapper OtherWrap = PIsLeft ? NextBin->Src2 : NextBin->Src1;
          auto EmitI32Bin = [&](IR::IROps BinOp) {
            if (BinOp == IR::IROps::OP_ADD) Function.I32Add();
            else if (BinOp == IR::IROps::OP_SUB) Function.I32Sub();
            else if (BinOp == IR::IROps::OP_AND) Function.I32And();
            else if (BinOp == IR::IROps::OP_OR) Function.I32Or();
            else Function.I32Xor();
          };
          if (NOp == IR::IROps::OP_SUB && PIsRight) {
            EmitI32Value(Function, IR, OtherWrap, GuestEntry);
            EmitI32Value(Function, IR, PSrc1, GuestEntry);
            EmitI32Value(Function, IR, PSrc2, GuestEntry);
            EmitI32Bin(ProducerOp);
          } else {
            EmitI32Value(Function, IR, PSrc1, GuestEntry);
            EmitI32Value(Function, IR, PSrc2, GuestEntry);
            EmitI32Bin(ProducerOp);
            EmitI32Value(Function, IR, OtherWrap, GuestEntry);
          }
          EmitI32Bin(NOp);
          Function.I64ExtendI32U();
          Function.LocalSet(LocalForRegister(NextDest));
          if (DeadFlagSkip.size() <= NextIdx) {
            DeadFlagSkip.resize(NextIdx + 1, 0);
          }
          DeadFlagSkip[NextIdx] = 1;
          Context.ClearKnownGPRConstants();
          return true;
        };
        if (IROp->Size == IR::OpSize::i32Bit) {
          const auto* AddOp = IR.GetOp<IR::IROp_Add>(CodeNode);
          if (TryFuseI32BinOpPair(CurOpIndex, CodeNode, IROp->Op, AddOp->Src1, AddOp->Src2)) {
            break;
          }
        }
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Add>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              Function.I32Add();
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && !SuppressMruConsumeDead && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Add>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Add(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      }
      case IR::IROps::OP_SUB: {
        // Z3-w280: Skip pure GPR OP_SUB whose destination temp GPR is strictly dead.
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const uint32_t DestBit = TempGPRBit(IR::PhysicalRegister(CodeNode));
          if (DestBit != 0 && (LiveAfterGpr[CurOpIndex] & DestBit) == 0) {
            break;
          }
        }
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Sub>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              Function.I32Sub();
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && !SuppressMruConsumeDead && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Sub>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Sub(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      }
      case IR::IROps::OP_WASMMADD: Context.Op_WasmMAdd(CodeNode, IROp); break;
      case IR::IROps::OP_WASMADDRSCALEADD: Context.Op_WasmAddrScaleAdd(CodeNode, IROp); break;
      case IR::IROps::OP_WASMBITFIELDANDSHIFT: Context.Op_WasmBitfieldAndShift(CodeNode, IROp); break;
      case IR::IROps::OP_WASMROTXOR: Context.Op_WasmRotXor(CodeNode, IROp); break;
      case IR::IROps::OP_WASMXORMUL: Context.Op_WasmXorMul(CodeNode, IROp); break;
      case IR::IROps::OP_WASMMASKALU: Context.Op_WasmMaskALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMSHIFTALU: Context.Op_WasmShiftALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMBITSELECT: Context.Op_WasmBitSelect(CodeNode, IROp); break;
      case IR::IROps::OP_WASMEXTENDALU: Context.Op_WasmExtendALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMMINMAX: Context.Op_WasmMinMax(CodeNode, IROp); break;
      case IR::IROps::OP_WASMABS: Context.Op_WasmAbs(CodeNode, IROp); break;
      case IR::IROps::OP_WASMTHREEWAYCMP: Context.Op_WasmThreeWayCmp(CodeNode, IROp); break;
      case IR::IROps::OP_NEG: {
        // General bit-mask fusion: (x & 1); neg; (...disjoint ops...); and mask
        // -> select(mask, 0, x & 1). Saves 6 Wasm ops per iteration in bitwise CRC/hash loops.
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Neg = IR.GetOp<IR::IROp_Neg>(CodeNode);
          const IR::PhysicalRegister NegDest(CodeNode);
          const auto NegSrc = PhysicalRegForValue(IR, Neg->Src);
          auto TryConst64Local = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
            if (W.IsInvalid() || W.IsImmediate()) {
              return false;
            }
            const auto* H = IR.GetOp<IR::IROp_Header>(W);
            if (H->Op == IR::IROps::OP_INLINECONSTANT) {
              Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant;
              return true;
            }
            if (H->Op == IR::IROps::OP_CONSTANT) {
              Out = IR.GetOp<IR::IROp_Constant>(W)->Constant;
              return true;
            }
            return false;
          };
          auto IsBool01FromPrev = [&]() -> bool {
            if (!NegSrc.has_value()) {
              return false;
            }
            for (size_t Back = CurOpIndex; Back > 0; --Back) {
              const size_t Idx = Back - 1;
              const auto* BH = BlockOps[Idx].second;
              if (BH->Op == IR::IROps::OP_GUESTOPCODE || BH->Op == IR::IROps::OP_INLINECONSTANT ||
                  BH->Op == IR::IROps::OP_CONSTANT || BH->Op == IR::IROps::OP_INVALIDATEFLAGS ||
                  (Idx < DeadFlagSkip.size() && DeadFlagSkip[Idx])) {
                continue;
              }
              if (BH->Op == IR::IROps::OP_AND || BH->Op == IR::IROps::OP_ANDWITHFLAGS) {
                const IR::PhysicalRegister BDest(BlockOps[Idx].first);
                if (BDest == *NegSrc && BH->Size == IR::OpSize::i32Bit) {
                  uint64_t C = 0;
                  if (BH->Op == IR::IROps::OP_AND) {
                    const auto* A = IR.GetOp<IR::IROp_And>(BlockOps[Idx].first);
                    return (TryConst64Local(A->Src2, C) && C == 1) || (TryConst64Local(A->Src1, C) && C == 1);
                  } else {
                    const auto* A = IR.GetOp<IR::IROp_AndWithFlags>(BlockOps[Idx].first);
                    return (TryConst64Local(A->Src2, C) && C == 1) || (TryConst64Local(A->Src1, C) && C == 1);
                  }
                }
              }
              return false;
            }
            return false;
          };
          if (Neg->Cond == IR::CondClass::AL && NegSrc.has_value() &&
              (NegDest.AsRegClass() == IR::RegClass::GPR || NegDest.AsRegClass() == IR::RegClass::GPRFixed) &&
              IsBool01FromPrev()) {
            size_t NextIdx = CurOpIndex + 1;
            bool SafeSkip = true;
            for (; NextIdx < BlockOps.size() && NextIdx <= CurOpIndex + 8; ++NextIdx) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                continue;
              }
              if (NOp == IR::IROps::OP_AND) {
                break;
              }
              // Allow skipping a single disjoint shift/add/sub (e.g., x86_64 `shr $1, %edx`).
              if (NOp == IR::IROps::OP_LSHR || NOp == IR::IROps::OP_LSHL || NOp == IR::IROps::OP_ASHR) {
                const IR::PhysicalRegister SDest(BlockOps[NextIdx].first);
                const auto* S = IR.GetOp<IR::IROp_Lshr>(BlockOps[NextIdx].first);
                const auto SS1 = PhysicalRegForValue(IR, S->Src1);
                const auto SS2 = PhysicalRegForValue(IR, S->Src2);
                if (SDest == NegDest || SDest == *NegSrc || (SS1 && *SS1 == NegDest) || (SS2 && *SS2 == NegDest)) {
                  SafeSkip = false;
                  break;
                }
                continue;
              }
              SafeSkip = false;
              break;
            }
            if (SafeSkip && NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_AND &&
                BlockOps[NextIdx].second->Size == IR::OpSize::i32Bit) {
              const IR::Ref AndNode = BlockOps[NextIdx].first;
              const auto* AndOp = IR.GetOp<IR::IROp_And>(AndNode);
              const IR::PhysicalRegister AndDest(AndNode);
              const auto A1 = PhysicalRegForValue(IR, AndOp->Src1);
              const auto A2 = PhysicalRegForValue(IR, AndOp->Src2);
              IR::OrderedNodeWrapper OtherWrap {};
              if (A1.has_value() && *A1 == NegDest && (!A2.has_value() || *A2 != NegDest)) {
                OtherWrap = AndOp->Src2;
              } else if (A2.has_value() && *A2 == NegDest && (!A1.has_value() || *A1 != NegDest)) {
                OtherWrap = AndOp->Src1;
              }
              const auto OtherReg = PhysicalRegForValue(IR, OtherWrap);
              const uint32_t DestBit = TempGPRBit(NegDest);
              const bool DestDeadAfter =
                NegDest == AndDest ||
                (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
              bool SkippedClobbersOtherOrSrc = false;
              for (size_t K = CurOpIndex + 1; K < NextIdx; ++K) {
                const auto KOp = BlockOps[K].second->Op;
                if (KOp == IR::IROps::OP_LSHR || KOp == IR::IROps::OP_LSHL || KOp == IR::IROps::OP_ASHR) {
                  const IR::PhysicalRegister KDest(BlockOps[K].first);
                  const auto* KS = IR.GetOp<IR::IROp_Lshr>(BlockOps[K].first);
                  const auto KS1 = PhysicalRegForValue(IR, KS->Src1);
                  const auto KS2 = PhysicalRegForValue(IR, KS->Src2);
                  if ((OtherReg && KDest == *OtherReg) || KDest == AndDest ||
                      (KS1 && *KS1 == AndDest) || (KS2 && *KS2 == AndDest)) {
                    SkippedClobbersOtherOrSrc = true;
                    break;
                  }
                }
              }
              if (!OtherWrap.IsInvalid() && DestDeadAfter && !SkippedClobbersOtherOrSrc &&
                  (AndDest.AsRegClass() == IR::RegClass::GPR || AndDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                Function.I32Const(0);
                EmitI32Value(Function, IR, Neg->Src, GuestEntry);
                Function.Select();
                Function.I64ExtendI32U();
                Function.LocalSet(LocalForRegister(AndDest));
                if (DeadFlagSkip.size() <= NextIdx) {
                  DeadFlagSkip.resize(NextIdx + 1, 0);
                }
                DeadFlagSkip[NextIdx] = 1;
                Context.ClearKnownGPRConstants();
                break;
              }
            }
          }
        }
        Context.Op_Neg(CodeNode, IROp);
        break;
      }
      case IR::IROps::OP_POPCOUNT:
      case IR::IROps::OP_FINDLSB:
      case IR::IROps::OP_FINDMSB:
      case IR::IROps::OP_FINDTRAILINGZEROES:
      case IR::IROps::OP_COUNTLEADINGZEROES: Context.Op_BitCount(CodeNode, IROp); break;
      case IR::IROps::OP_REV:
      case IR::IROps::OP_RBIT: Context.Op_ByteSwap(CodeNode, IROp); break;
      case IR::IROps::OP_SPILLREGISTER:
      case IR::IROps::OP_FILLREGISTER: Context.Op_Spill(CodeNode, IROp); break;
      case IR::IROps::OP_CACHELINEZERO: EmitCacheLineZero(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CACHELINECLEAR:
      case IR::IROps::OP_CACHELINECLEAN: EmitCacheMaintenance(Context, CodeNode, IROp); break;
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_MEMCPY:
      case IR::IROps::OP_WASMREPMEMSET32:
      case IR::IROps::OP_WASMREPMEMCPY32: Context.Op_StringMemory(CodeNode, IROp); break;
      case IR::IROps::OP_PUSH:
      case IR::IROps::OP_POP:
      case IR::IROps::OP_PUSHTWO:
      case IR::IROps::OP_POPTWO: Context.Op_Stack(CodeNode, IROp); break;
      case IR::IROps::OP_MUL:
        if (!CheckTF && !SuppressMruConsumeDead && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Mul>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Multiply(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      case IR::IROps::OP_UMUL:
      case IR::IROps::OP_UMULL:
      case IR::IROps::OP_SMULL:
      case IR::IROps::OP_MULH:
      case IR::IROps::OP_UMULH: Context.Op_Multiply(CodeNode, IROp); break;
      case IR::IROps::OP_DIV:
      case IR::IROps::OP_UDIV: EmitDivision(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CRC32: EmitChecksum(Context, CodeNode, IROp); break;
      case IR::IROps::OP_PCLMUL: EmitCarrylessMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VAESIMC:
      case IR::IROps::OP_VAESENC:
      case IR::IROps::OP_VAESENCLAST:
      case IR::IROps::OP_VAESDEC:
      case IR::IROps::OP_VAESDECLAST:
      case IR::IROps::OP_VAESKEYGENASSIST: EmitAESCrypto(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHA1H:
      case IR::IROps::OP_VSHA1C:
      case IR::IROps::OP_VSHA1P:
      case IR::IROps::OP_VSHA1M:
      case IR::IROps::OP_VSHA1SU1: EmitSHA1(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHA256U0:
      case IR::IROps::OP_VSHA256U1:
      case IR::IROps::OP_WASMSHA256RNDS2:
      case IR::IROps::OP_VSHA256H:
      case IR::IROps::OP_VSHA256H2: EmitSHA256(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ANDSHIFT:
      case IR::IROps::OP_XORSHIFT:
      case IR::IROps::OP_XORNSHIFT: EmitScalarLogicalShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUCMPGT: EmitVectorUnsignedCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CASPAIR: EmitAtomicPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CAS:
      case IR::IROps::OP_ATOMICSWAP:
      case IR::IROps::OP_ATOMICFETCHADD:
      case IR::IROps::OP_ATOMICFETCHSUB:
      case IR::IROps::OP_ATOMICFETCHAND:
      case IR::IROps::OP_ATOMICFETCHCLR:
      case IR::IROps::OP_ATOMICFETCHOR:
      case IR::IROps::OP_ATOMICFETCHNEG:
      case IR::IROps::OP_ATOMICFETCHXOR: Context.Op_Atomic(CodeNode, IROp); break;
      case IR::IROps::OP_FENCE: Context.Op_Fence(CodeNode, IROp); break;
      case IR::IROps::OP_YIELD:
        // x86 PAUSE is a spin hint; use a conservative shared-memory fence. Scheduling remains at block boundaries.
        Function.AtomicFence();
        break;
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
        Context.Op_CarryArithmetic(CodeNode, IROp);
        break;
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
        Context.Op_CarryArithmetic(CodeNode, IROp);
        Context.PendingCarryInvert = !SystemImports.IsArm64Guest;
        break;
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_SBBNZCV:
        Context.Op_CarryArithmetic(CodeNode, IROp);
        Context.PendingCarryInvert = false;
        break;
      case IR::IROps::OP_CARRYINVERT:
        Context.Op_CarryArithmetic(CodeNode, IROp);
        Context.PendingCarryInvert = !Context.PendingCarryInvert;
        break;
      case IR::IROps::OP_RMIFNZCV:
        Context.Op_RmifNZCV(CodeNode, IROp);
        if ((IR.GetOp<IR::IROp_RmifNZCV>(CodeNode)->Mask & 0x2u) != 0) {
          Context.PendingCarryInvert = false;
        }
        break;
      case IR::IROps::OP_SETSMALLNZV: Context.Op_SetSmallNZV(CodeNode, IROp); break;
      case IR::IROps::OP_TESTNZ:
        Context.Op_TestFlags(CodeNode, IROp);
        Context.PendingCarryInvert = !SystemImports.IsArm64Guest;
        break;
      case IR::IROps::OP_TESTZ: Context.Op_TestFlags(CodeNode, IROp); break;
      case IR::IROps::OP_CMPPAIRZ: EmitCmpPairZ(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ANDWITHFLAGS:
        if (CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex]) {
          Context.Op_AndNoFlags(CodeNode, IROp);
        } else {
          Context.Op_AndWithFlags(CodeNode, IROp);
          Context.PendingCarryInvert = !SystemImports.IsArm64Guest;
        }
        break;
      case IR::IROps::OP_ADDWITHFLAGS:
        if (CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex]) {
          Context.Op_AddSubNoFlags(CodeNode, IROp);
        } else {
          Context.Op_AddSubFlags(CodeNode, IROp);
          Context.PendingCarryInvert = !SystemImports.IsArm64Guest;
        }
        break;
      case IR::IROps::OP_SUBWITHFLAGS:
        if (CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex]) {
          Context.Op_AddSubNoFlags(CodeNode, IROp);
        } else {
          Context.Op_AddSubFlags(CodeNode, IROp);
          Context.PendingCarryInvert = false;
        }
        break;
      case IR::IROps::OP_ADDNZCV:
        Context.Op_AddSubFlags(CodeNode, IROp);
        Context.PendingCarryInvert = !SystemImports.IsArm64Guest;
        break;
      case IR::IROps::OP_SUBNZCV: {
        // H1-w279: When a 32/64-bit SubNZCV feeds directly into a carry
        // arithmetic op that only reads bit 29 (C = Src1 >=u Src2) and
        // unconditionally overwrites all NZCV bits, emit only bit 29.
        bool EmittedCarryOnly = false;
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit)) {
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_SBBWITHFLAGS || NOp == IR::IROps::OP_SBBNZCV ||
                NOp == IR::IROps::OP_ADCWITHFLAGS || NOp == IR::IROps::OP_ADCNZCV) {
              const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(CodeNode);
              if (IROp->Size == IR::OpSize::i32Bit) {
                EmitI32Value(Function, IR, Sub->Src1, GuestEntry);
                EmitI32Value(Function, IR, Sub->Src2, GuestEntry);
                Function.I32GeU();
              } else {
                EmitValue(Function, IR, Sub->Src1, GuestEntry);
                EmitValue(Function, IR, Sub->Src2, GuestEntry);
                Function.I64GeU();
              }
              Function.I32Const(29);
              Function.I32Shl();
              Function.LocalSet(WasmNZCVLocal);
              EmittedCarryOnly = true;
            }
          }
        }
        if (!EmittedCarryOnly) {
          Context.Op_AddSubFlags(CodeNode, IROp);
        }
        Context.PendingCarryInvert = false;
        break;
      }
      case IR::IROps::OP_NOT: Context.Op_Not(CodeNode, IROp); break;
      case IR::IROps::OP_ANDN:
      case IR::IROps::OP_ADDSHIFT:
      case IR::IROps::OP_SUBSHIFT: EmitScalarCompound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_AND:
        // H2-w344: Trim redundant `& mask` (where bit 0 is 1, e.g. `& 0xff`) when the
        // non-constant operand is a proven [0, 1] OP_NZCVSELECT with no clobber between.
        if (!CheckTF && IROp->Size <= IR::OpSize::i64Bit) {
          const auto* Op = IR.GetOp<IR::IROp_And>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          if (!DestReg.IsInvalid() &&
              (DestReg.AsRegClass() == IR::RegClass::GPR || DestReg.AsRegClass() == IR::RegClass::GPRFixed)) {
            uint64_t MaskC = 0;
            IR::OrderedNodeWrapper BoolSrc {};
            if (Context.TryResolveConstantValue(Op->Src2, MaskC) && (MaskC & 1ULL) == 1ULL) {
              BoolSrc = Op->Src1;
            } else if (Context.TryResolveConstantValue(Op->Src1, MaskC) && (MaskC & 1ULL) == 1ULL) {
              BoolSrc = Op->Src2;
            }
            if (!BoolSrc.IsInvalid() && !BoolSrc.IsImmediate()) {
              const IR::Ref BoolNode = IR.GetNode(BoolSrc);
              const IR::PhysicalRegister SrcReg(BoolNode);
              if (!SrcReg.IsInvalid() &&
                  (SrcReg.AsRegClass() == IR::RegClass::GPR || SrcReg.AsRegClass() == IR::RegClass::GPRFixed)) {
                const uint32_t SrcLocal = LocalForRegister(SrcReg);
                bool Proven01 = false;
                const size_t Lim = CurOpIndex > 16 ? CurOpIndex - 16 : 0;
                for (size_t Scan = CurOpIndex; Scan-- > Lim;) {
                  const auto [SN, SH] = BlockOps[Scan];
                  if (SN == BoolNode) {
                    if (SH->Op == IR::IROps::OP_NZCVSELECT && SH->Size <= IR::OpSize::i64Bit) {
                      const auto* Sel = IR.GetOp<IR::IROp_NZCVSelect>(SN);
                      uint64_t T = 0, F = 0;
                      if (Context.TryResolveConstantValue(Sel->TrueVal, T) &&
                          Context.TryResolveConstantValue(Sel->FalseVal, F) &&
                          T <= 1ULL && F <= 1ULL) {
                        Proven01 = true;
                      }
                    }
                    break;
                  }
                  if ((kTempGprMeta[static_cast<size_t>(SH->Op)] & 0x10u) != 0u ||
                      SH->Op == IR::IROps::OP_STOREREGISTER) {
                    const IR::PhysicalRegister WR(SN);
                    if (!WR.IsInvalid() &&
                        (WR.AsRegClass() == IR::RegClass::GPR || WR.AsRegClass() == IR::RegClass::GPRFixed) &&
                        LocalForRegister(WR) == SrcLocal) {
                      break;
                    }
                  }
                  if (SH->Op == IR::IROps::OP_SYSCALL || SH->Op == IR::IROps::OP_WASMSYSCALL ||
                      SH->Op == IR::IROps::OP_THUNK || SH->Op == IR::IROps::OP_CALLBACKRETURN) {
                    break;
                  }
                }
                if (Proven01) {
                  EmitValue(Function, IR, BoolSrc, GuestEntry);
                  Function.LocalSet(LocalForRegister(DestReg));
                  Context.ClearKnownGPRConstants();
                  break;
                }
              }
            }
          }
        }
        [[fallthrough]];
      case IR::IROps::OP_OR:
      case IR::IROps::OP_XOR:
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_And>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              if (IROp->Op == IR::IROps::OP_AND) {
                Function.I32And();
              } else if (IROp->Op == IR::IROps::OP_OR) {
                Function.I32Or();
              } else {
                Function.I32Xor();
              }
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && !SuppressMruConsumeDead && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_And>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Bitwise(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      case IR::IROps::OP_ORLSHL:
      case IR::IROps::OP_ORLSHR:
      case IR::IROps::OP_ORNROR: Context.Op_OrShift(CodeNode, IROp); break;
      case IR::IROps::OP_LSHL:
      case IR::IROps::OP_LSHR:
      case IR::IROps::OP_ASHR: {
        // Fuse shift + bitwise (e.g., x86_64 xorshift64 `x ^= x << k` / `x ^= x >> k`)
        // directly on the Wasm operand stack, eliminating the temp local round-trip.
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex + 1 < BlockOps.size()) {
          IR::OrderedNodeWrapper ShiftSrc1 {};
          IR::OrderedNodeWrapper ShiftSrc2 {};
          if (IROp->Op == IR::IROps::OP_LSHL) {
            const auto* S = IR.GetOp<IR::IROp_Lshl>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          } else if (IROp->Op == IR::IROps::OP_LSHR) {
            const auto* S = IR.GetOp<IR::IROp_Lshr>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          } else {
            const auto* S = IR.GetOp<IR::IROp_Ashr>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          }
          const IR::PhysicalRegister ShiftDest(CodeNode);
          uint64_t ConstShift = 0;
          if (!ShiftSrc1.IsInvalid() &&
              (ShiftDest.AsRegClass() == IR::RegClass::GPR || ShiftDest.AsRegClass() == IR::RegClass::GPRFixed) &&
              TryGetIntegerConstant(IR, ShiftSrc2, ConstShift)) {
            const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
            const uint32_t MaskedShift = static_cast<uint32_t>(ConstShift & (BitWidth - 1));
            size_t NextIdx = CurOpIndex + 1;
            while (NextIdx < BlockOps.size()) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                  NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                  (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                ++NextIdx;
                continue;
              }
              break;
            }
            if (NextIdx < BlockOps.size()) {
              const auto* NextHdr = BlockOps[NextIdx].second;
              const auto NOp = NextHdr->Op;
              if ((NOp == IR::IROps::OP_XOR || NOp == IR::IROps::OP_AND || NOp == IR::IROps::OP_OR ||
                   NOp == IR::IROps::OP_ADD || NOp == IR::IROps::OP_SUB) &&
                  NextHdr->Size == IROp->Size) {
                const IR::Ref BinNode = BlockOps[NextIdx].first;
                IR::OrderedNodeWrapper BinSrc1 {};
                IR::OrderedNodeWrapper BinSrc2 {};
                if (NOp == IR::IROps::OP_ADD) {
                  const auto* Op = IR.GetOp<IR::IROp_Add>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                } else if (NOp == IR::IROps::OP_SUB) {
                  const auto* Op = IR.GetOp<IR::IROp_Sub>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                } else {
                  const auto* Op = IR.GetOp<IR::IROp_And>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                }
                const IR::PhysicalRegister BinDest(BinNode);
                const auto B1 = PhysicalRegForValue(IR, BinSrc1);
                const auto B2 = PhysicalRegForValue(IR, BinSrc2);
                const bool ShiftIsLeft = (B1.has_value() && *B1 == ShiftDest && (!B2.has_value() || *B2 != ShiftDest));
                const bool ShiftIsRight = (B2.has_value() && *B2 == ShiftDest && (!B1.has_value() || *B1 != ShiftDest));
                IR::OrderedNodeWrapper OtherWrap {};
                if (ShiftIsLeft) {
                  OtherWrap = BinSrc2;
                } else if (ShiftIsRight) {
                  OtherWrap = BinSrc1;
                }
                const uint32_t DestBit = TempGPRBit(ShiftDest);
                const bool FixedDeadAfter = [&]() noexcept {
                  if (ShiftDest.AsRegClass() != IR::RegClass::GPRFixed || ShiftDest.Reg >= Wasm64FixedGPRCount) {
                    return false;
                  }
                  const size_t Limit = std::min(BlockOps.size(), NextIdx + 8);
                  for (size_t K = NextIdx + 1; K < Limit; ++K) {
                    const auto* H = BlockOps[K].second;
                    const auto Op = H->Op;
                    if (Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INLINECONSTANT ||
                        Op == IR::IROps::OP_CONSTANT || Op == IR::IROps::OP_INVALIDATEFLAGS ||
                        (K < DeadFlagSkip.size() && DeadFlagSkip[K])) {
                      continue;
                    }
                    const uint8_t NumArgs = static_cast<uint8_t>(kTempGprMeta[static_cast<size_t>(Op)] & 0x0Fu);
                    for (uint8_t A = 0; A < NumArgs; ++A) {
                      const auto R = PhysicalRegForValue(IR, H->Args[A]);
                      if (R.has_value() && *R == ShiftDest) {
                        return false;
                      }
                    }
                    const bool IsPureOverwrite =
                      Op == IR::IROps::OP_LSHL || Op == IR::IROps::OP_LSHR || Op == IR::IROps::OP_ASHR ||
                      Op == IR::IROps::OP_OR || Op == IR::IROps::OP_XOR || Op == IR::IROps::OP_AND ||
                      Op == IR::IROps::OP_ADD || Op == IR::IROps::OP_SUB || Op == IR::IROps::OP_MUL ||
                      Op == IR::IROps::OP_BFE || Op == IR::IROps::OP_SBFE;
                    if (IsPureOverwrite && (H->Size == IR::OpSize::i64Bit || H->Size == IR::OpSize::i32Bit)) {
                      const IR::PhysicalRegister KDest(BlockOps[K].first);
                      if (KDest.AsRegClass() == IR::RegClass::GPRFixed && KDest.Reg == ShiftDest.Reg) {
                        return true;
                      }
                      continue;
                    }
                    return false;
                  }
                  return false;
                }();
                const bool DestDeadAfter =
                  ShiftDest == BinDest ||
                  (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0) ||
                  FixedDeadAfter;
                if (!OtherWrap.IsInvalid() && DestDeadAfter &&
                    (BinDest.AsRegClass() == IR::RegClass::GPR || BinDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                  const bool EmitShiftFirst = (NOp == IR::IROps::OP_SUB && ShiftIsLeft);
                  auto EmitShifted = [&]() {
                    if (BitWidth == 32) {
                      EmitI32Value(Function, IR, ShiftSrc1, GuestEntry);
                      if (MaskedShift != 0) {
                        Function.I32Const(static_cast<int32_t>(MaskedShift));
                        if (IROp->Op == IR::IROps::OP_LSHL) Function.I32Shl();
                        else if (IROp->Op == IR::IROps::OP_LSHR) Function.I32ShrU();
                        else Function.I32ShrS();
                      }
                    } else {
                      EmitValue(Function, IR, ShiftSrc1, GuestEntry);
                      if (MaskedShift != 0) {
                        Function.I64Const(static_cast<int64_t>(MaskedShift));
                        if (IROp->Op == IR::IROps::OP_LSHL) Function.I64Shl();
                        else if (IROp->Op == IR::IROps::OP_LSHR) Function.I64ShrU();
                        else Function.I64ShrS();
                      }
                    }
                  };
                  if (BitWidth == 32) {
                    if (EmitShiftFirst) {
                      EmitShifted();
                      EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                    } else {
                      EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                      EmitShifted();
                    }
                    if (NOp == IR::IROps::OP_XOR) Function.I32Xor();
                    else if (NOp == IR::IROps::OP_AND) Function.I32And();
                    else if (NOp == IR::IROps::OP_OR) Function.I32Or();
                    else if (NOp == IR::IROps::OP_ADD) Function.I32Add();
                    else Function.I32Sub();
                    Function.I64ExtendI32U();
                  } else {
                    if (EmitShiftFirst) {
                      EmitShifted();
                      EmitValue(Function, IR, OtherWrap, GuestEntry);
                    } else {
                      EmitValue(Function, IR, OtherWrap, GuestEntry);
                      EmitShifted();
                    }
                    if (NOp == IR::IROps::OP_XOR) Function.I64Xor();
                    else if (NOp == IR::IROps::OP_AND) Function.I64And();
                    else if (NOp == IR::IROps::OP_OR) Function.I64Or();
                    else if (NOp == IR::IROps::OP_ADD) Function.I64Add();
                    else Function.I64Sub();
                  }
                  Function.LocalSet(LocalForRegister(BinDest));
                  if (DeadFlagSkip.size() <= NextIdx) {
                    DeadFlagSkip.resize(NextIdx + 1, 0);
                  }
                  DeadFlagSkip[NextIdx] = 1;
                  Context.ClearKnownGPRConstants();
                  break;
                }
              }
            }
          }
        }
        Context.Op_Shift(CodeNode, IROp);
        break;
      }
      case IR::IROps::OP_ROR: Context.Op_Rotate(CodeNode, IROp); break;
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS: EmitShiftFlags(Context, CodeNode, IROp); break;
      case IR::IROps::OP_BFXIL:
      case IR::IROps::OP_BFI: Context.Op_InsertBits(CodeNode, IROp); break;
      case IR::IROps::OP_BFE:
      case IR::IROps::OP_SBFE: {
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (IROp->Op == IR::IROps::OP_BFE) {
          for (const auto& XProbe : XSaveEntryProbes) {
            if (!XProbe.AfterNode && XProbe.DynamicAvxBit2 && XProbe.TriggerNode == CodeNode) {
              EmitValue(Function, IR, XProbe.MaskSrc, GuestEntry);
              Function.I64Const(4);
              Function.I64And();
              Function.I64Eqz();
              Function.I32Eqz();
              Function.If();
              EmitValue(Function, IR, XProbe.BaseAddr, GuestEntry);
              EmitWideStoreSpanPreProbe(Context, 832);
              Function.Else();
              EmitValue(Function, IR, XProbe.BaseAddr, GuestEntry);
              EmitWideStoreSpanPreProbe(Context, 520);
              Function.End();
              break;
            }
          }
        }
#endif
        // General bit-mask fusion: sbfx(x, 0, 1); (...disjoint ops...); and mask
        // -> select(mask, 0, x & 1). Saves 5 Wasm ops per iteration in arm64 bitwise CRC/hash loops.
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex + 1 < BlockOps.size()) {
          const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(CodeNode);
          const IR::PhysicalRegister SbfeDest(CodeNode);
          const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
          if (Sbfe->Width == 1 && Sbfe->lsb == 0 && !Sbfe->Src.IsInvalid() &&
              (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed)) {
            size_t NextIdx = CurOpIndex + 1;
            bool SafeSkip = true;
            for (; NextIdx < BlockOps.size() && NextIdx <= CurOpIndex + 8; ++NextIdx) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                continue;
              }
              if (NOp == IR::IROps::OP_AND) {
                break;
              }
              // Allow skipping disjoint arm64 `subs w3, w3, #1` between `sbfx` and `and`.
              if (NOp == IR::IROps::OP_SUBWITHFLAGS) {
                const IR::PhysicalRegister SDest(BlockOps[NextIdx].first);
                const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(BlockOps[NextIdx].first);
                const auto SS1 = PhysicalRegForValue(IR, Sub->Src1);
                const auto SS2 = PhysicalRegForValue(IR, Sub->Src2);
                if (SDest == SbfeDest || (SbfeSrc && SDest == *SbfeSrc) ||
                    (SS1 && *SS1 == SbfeDest) || (SS2 && *SS2 == SbfeDest)) {
                  SafeSkip = false;
                  break;
                }
                continue;
              }
              SafeSkip = false;
              break;
            }
            if (SafeSkip && NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_AND &&
                BlockOps[NextIdx].second->Size == IR::OpSize::i32Bit) {
              const IR::Ref AndNode = BlockOps[NextIdx].first;
              const auto* AndOp = IR.GetOp<IR::IROp_And>(AndNode);
              const IR::PhysicalRegister AndDest(AndNode);
              const auto A1 = PhysicalRegForValue(IR, AndOp->Src1);
              const auto A2 = PhysicalRegForValue(IR, AndOp->Src2);
              IR::OrderedNodeWrapper OtherWrap {};
              if (A1.has_value() && *A1 == SbfeDest && (!A2.has_value() || *A2 != SbfeDest)) {
                OtherWrap = AndOp->Src2;
              } else if (A2.has_value() && *A2 == SbfeDest && (!A1.has_value() || *A1 != SbfeDest)) {
                OtherWrap = AndOp->Src1;
              }
              const auto OtherReg = PhysicalRegForValue(IR, OtherWrap);
              const uint32_t DestBit = TempGPRBit(SbfeDest);
              const bool DestDeadAfter =
                SbfeDest == AndDest ||
                (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
              bool SkippedClobbersOtherOrDest = false;
              for (size_t K = CurOpIndex + 1; K < NextIdx; ++K) {
                if (BlockOps[K].second->Op == IR::IROps::OP_SUBWITHFLAGS) {
                  const IR::PhysicalRegister KDest(BlockOps[K].first);
                  const auto* KSub = IR.GetOp<IR::IROp_SubWithFlags>(BlockOps[K].first);
                  const auto KS1 = PhysicalRegForValue(IR, KSub->Src1);
                  const auto KS2 = PhysicalRegForValue(IR, KSub->Src2);
                  if ((OtherReg && KDest == *OtherReg) || KDest == AndDest ||
                      (KS1 && *KS1 == AndDest) || (KS2 && *KS2 == AndDest)) {
                    SkippedClobbersOtherOrDest = true;
                    break;
                  }
                }
              }
              if (!OtherWrap.IsInvalid() && DestDeadAfter && !SkippedClobbersOtherOrDest &&
                  (AndDest.AsRegClass() == IR::RegClass::GPR || AndDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                Function.I32Const(0);
                EmitI32Value(Function, IR, Sbfe->Src, GuestEntry);
                Function.I32Const(1);
                Function.I32And();
                Function.Select();
                Function.I64ExtendI32U();
                Function.LocalSet(LocalForRegister(AndDest));
                if (DeadFlagSkip.size() <= NextIdx) {
                  DeadFlagSkip.resize(NextIdx + 1, 0);
                }
                DeadFlagSkip[NextIdx] = 1;
                Context.ClearKnownGPRConstants();
                break;
              }
            }
          }
        }
        // H2-w344: Trim redundant BFE(lsb=0, width>=1) on a proven [0, 1] OP_NZCVSELECT.
        if (!CheckTF && IROp->Op == IR::IROps::OP_BFE && IROp->Size <= IR::OpSize::i64Bit) {
          const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          if (Bfe->lsb == 0 && Bfe->Width >= 1 && !Bfe->Src.IsInvalid() && !Bfe->Src.IsImmediate() &&
              !DestReg.IsInvalid() &&
              (DestReg.AsRegClass() == IR::RegClass::GPR || DestReg.AsRegClass() == IR::RegClass::GPRFixed)) {
            const IR::Ref BoolNode = IR.GetNode(Bfe->Src);
            const IR::PhysicalRegister SrcReg(BoolNode);
            if (!SrcReg.IsInvalid() &&
                (SrcReg.AsRegClass() == IR::RegClass::GPR || SrcReg.AsRegClass() == IR::RegClass::GPRFixed)) {
              const uint32_t SrcLocal = LocalForRegister(SrcReg);
              bool Proven01 = false;
              const size_t Lim = CurOpIndex > 16 ? CurOpIndex - 16 : 0;
              for (size_t Scan = CurOpIndex; Scan-- > Lim;) {
                const auto [SN, SH] = BlockOps[Scan];
                if (SN == BoolNode) {
                  if (SH->Op == IR::IROps::OP_NZCVSELECT && SH->Size <= IR::OpSize::i64Bit) {
                    const auto* Sel = IR.GetOp<IR::IROp_NZCVSelect>(SN);
                    uint64_t T = 0, F = 0;
                    if (Context.TryResolveConstantValue(Sel->TrueVal, T) &&
                        Context.TryResolveConstantValue(Sel->FalseVal, F) &&
                        T <= 1ULL && F <= 1ULL) {
                      Proven01 = true;
                    }
                  }
                  break;
                }
                if ((kTempGprMeta[static_cast<size_t>(SH->Op)] & 0x10u) != 0u ||
                    SH->Op == IR::IROps::OP_STOREREGISTER) {
                  const IR::PhysicalRegister WR(SN);
                  if (!WR.IsInvalid() &&
                      (WR.AsRegClass() == IR::RegClass::GPR || WR.AsRegClass() == IR::RegClass::GPRFixed) &&
                      LocalForRegister(WR) == SrcLocal) {
                    break;
                  }
                }
                if (SH->Op == IR::IROps::OP_SYSCALL || SH->Op == IR::IROps::OP_WASMSYSCALL ||
                    SH->Op == IR::IROps::OP_THUNK || SH->Op == IR::IROps::OP_CALLBACKRETURN) {
                  break;
                }
              }
              if (Proven01) {
                EmitValue(Function, IR, Bfe->Src, GuestEntry);
                Function.LocalSet(LocalForRegister(DestReg));
                Context.ClearKnownGPRConstants();
                break;
              }
            }
          }
        }
        Context.Op_ExtractBits(CodeNode, IROp);
        break;
      }
      case IR::IROps::OP_EXTR:
      case IR::IROps::OP_PDEP:
      case IR::IROps::OP_PEXT:
      case IR::IROps::OP_MASKGENERATEFROMBITWIDTH: EmitBitManipulation(Context, CodeNode, IROp); break;
      case IR::IROps::OP_PARITY: Context.Op_Parity(CodeNode, IROp); break;
      case IR::IROps::OP_EXITFUNCTION: Context.Op_ExitFunction(CodeNode, IROp); break;
      case IR::IROps::OP_VSSHLL:
      case IR::IROps::OP_VSSHLL2: EmitVectorSignedWidenShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSRSHR:
      case IR::IROps::OP_VSQSHL: EmitVectorSaturatingShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSDOT4:
      case IR::IROps::OP_VSDOT4: EmitVectorDot(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCVTL2: EmitVectorFloatWidenHigh(Context, CodeNode, IROp); break;
      default: EmitUnsupported(IROp);
      }

      if (Context.RegionDeferredExtRetFlagKinds != 0) {
        const bool IsDowngraded = CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex];
        bool WroteNZCV = false;
        if (!IsDowngraded) {
          switch (IROp->Op) {
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_AXFLAG:
          case IR::IROps::OP_ADDNZCV:
          case IR::IROps::OP_SUBNZCV:
          case IR::IROps::OP_ADDWITHFLAGS:
          case IR::IROps::OP_SUBWITHFLAGS:
          case IR::IROps::OP_ANDWITHFLAGS:
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
          case IR::IROps::OP_CARRYINVERT:
          case IR::IROps::OP_ADCNZCV:
          case IR::IROps::OP_SBBNZCV:
          case IR::IROps::OP_ADCWITHFLAGS:
          case IR::IROps::OP_SBBWITHFLAGS:
          case IR::IROps::OP_ADCZEROWITHFLAGS:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_RMIFNZCV:
          case IR::IROps::OP_SETSMALLNZV:
          case IR::IROps::OP_SHIFTFLAGS:
          case IR::IROps::OP_ROTATEFLAGS:
          case IR::IROps::OP_NEG:
          case IR::IROps::OP_FCMP:
          case IR::IROps::OP_CMPPAIRZ:
          case IR::IROps::OP_RDRAND:
            WroteNZCV = true;
            break;
          case IR::IROps::OP_STORECONTEXTINDEXED:
          case IR::IROps::OP_CONTEXTCLEAR:
            WroteNZCV = true;
            break;
          case IR::IROps::OP_STORECONTEXT: {
            const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
            WroteNZCV = ContextAccessOverlapsRawFlags(Store->Offset, ContextAccessBytes(IROp->Size));
            break;
          }
          case IR::IROps::OP_STORECONTEXTPAIR: {
            const auto* Store = IR.GetOp<IR::IROp_StoreContextPair>(CodeNode);
            WroteNZCV = ContextAccessOverlapsRawFlags(Store->Offset, ContextAccessBytes(IROp->Size) * 2);
            break;
          }
          default:
            break;
          }
        }
        if (WroteNZCV) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
      }

      if (!Context.SawTerminator) {
        const auto BitMask = [IROp]() noexcept {
          const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
          return BitWidth == 64 ? ~uint64_t {0} : ((uint64_t {1} << BitWidth) - 1);
        };
        switch (IROp->Op) {
        case IR::IROps::OP_BEGINBLOCK:
        case IR::IROps::OP_ENDBLOCK:
        case IR::IROps::OP_INVALIDATEFLAGS:
        case IR::IROps::OP_GUESTOPCODE:
        case IR::IROps::OP_INLINECONSTANT:
        case IR::IROps::OP_INLINEENTRYPOINTOFFSET:
        case IR::IROps::OP_STOREPF:
        case IR::IROps::OP_STOREAF:
        case IR::IROps::OP_STORENZCV:
        case IR::IROps::OP_STOREMEM:
        case IR::IROps::OP_STOREMEMTSO:
          break;
        case IR::IROps::OP_CONSTANT:
          Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode),
                                      IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant & BitMask());
          break;
        case IR::IROps::OP_ENTRYPOINTOFFSET: {
          const uint64_t Target =
            GuestEntry + static_cast<uint64_t>(IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode)->Offset);
          Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Target & BitMask());
          break;
        }
        case IR::IROps::OP_STOREREGISTER: {
          uint64_t Val = 0;
          const auto ValueWrapper = IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value;
          const bool SrcZExt32 = (IROp->Size == IR::OpSize::i32Bit) || Context.IsKnownZeroExt32Wrapper(ValueWrapper);
          if (Context.TryResolveConstantValue(ValueWrapper, Val)) {
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Val & BitMask());
          } else {
            const auto BasePage = Context.TryResolveReadOnlyBasePage(ValueWrapper);
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), std::nullopt);
            Context.SetKnownReadOnlyBasePage(IR::PhysicalRegister(CodeNode), BasePage);
            Context.SetKnownZeroExt32GPR(IR::PhysicalRegister(CodeNode), SrcZExt32);
          }
          break;
        }
        case IR::IROps::OP_COPY: {
          uint64_t Val = 0;
          const auto SourceWrapper = IR.GetOp<IR::IROp_Copy>(CodeNode)->Source;
          const bool SrcZExt32 = (IROp->Size == IR::OpSize::i32Bit) || Context.IsKnownZeroExt32Wrapper(SourceWrapper);
          if (Context.TryResolveConstantValue(SourceWrapper, Val)) {
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Val & BitMask());
          } else {
            const auto BasePage = Context.TryResolveReadOnlyBasePage(SourceWrapper);
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), std::nullopt);
            Context.SetKnownReadOnlyBasePage(IR::PhysicalRegister(CodeNode), BasePage);
            Context.SetKnownZeroExt32GPR(IR::PhysicalRegister(CodeNode), SrcZExt32);
          }
          break;
        }
        case IR::IROps::OP_ADDSHIFT: {
          const auto* AS = IR.GetOp<IR::IROp_AddShift>(CodeNode);
          std::optional<uint64_t> BasePage;
          if (IROp->Size == IR::OpSize::i64Bit && AS->Shift == IR::ShiftType::LSL) {
            BasePage = Context.TryResolveReadOnlyBasePage(AS->Src1);
          }
          const IR::PhysicalRegister Dst(CodeNode);
          Context.SetKnownGPRConstant(Dst, std::nullopt);
          if (BasePage) {
            Context.SetKnownReadOnlyBasePage(Dst, BasePage);
          }
          break;
        }
        case IR::IROps::OP_STORECONTEXT: {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          const uint64_t Bytes = ContextAccessBytes(IROp->Size);
          for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t RegOff = offsetof(FEXCore::Core::CPUState, gregs[0]) + i * sizeof(uint64_t);
            if (Store->Offset < RegOff + sizeof(uint64_t) && Store->Offset + Bytes > RegOff) {
              Context.KnownFixedGPRConstants[i].reset();
              Context.KnownFixedReadOnlyBasePage[i].reset();
              Context.KnownFixedZeroExt32GPRMask &= ~(1u << i);
            }
          }
          break;
        }
        default: {
          // Z2 W581: L1-resident dest-class table replacing out-of-line GetHasDest() +
          // 14-op clobber chain + 21-case ProvenZExt32 switch on every EmitBlockOp op.
          constexpr uint8_t kEDCClobber = 1u << 0;
          constexpr uint8_t kEDCAluI32  = 1u << 1;
          constexpr uint8_t kEDCSpecial = 1u << 2;
          static constexpr auto kEmitDestClass = []() constexpr {
            std::array<uint8_t, kTgpTableSize> T {};
            for (const IR::IROps Op : {
                     IR::IROps::OP_POP, IR::IROps::OP_POPTWO, IR::IROps::OP_DIV,
                     IR::IROps::OP_UDIV, IR::IROps::OP_CPUID, IR::IROps::OP_XGETBV,
                     IR::IROps::OP_CASPAIR, IR::IROps::OP_LOADMEMPAIR,
                     IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_STORECONTEXTPAIR,
                     IR::IROps::OP_THUNK, IR::IROps::OP_MEMCPY, IR::IROps::OP_MEMSET,
                     IR::IROps::OP_PUSHTWO}) {
              const size_t Idx = static_cast<size_t>(Op);
              if (Idx < kTgpTableSize) T[Idx] |= kEDCClobber;
            }
            for (const IR::IROps Op : {
                     IR::IROps::OP_ADD, IR::IROps::OP_SUB, IR::IROps::OP_MUL,
                     IR::IROps::OP_XOR, IR::IROps::OP_AND, IR::IROps::OP_OR,
                     IR::IROps::OP_NOT, IR::IROps::OP_LSHL, IR::IROps::OP_LSHR,
                     IR::IROps::OP_ASHR, IR::IROps::OP_ADDWITHFLAGS,
                     IR::IROps::OP_SUBWITHFLAGS, IR::IROps::OP_ANDWITHFLAGS,
                     IR::IROps::OP_POPCOUNT, IR::IROps::OP_NZCVSELECT,
                     IR::IROps::OP_SELECT}) {
              const size_t Idx = static_cast<size_t>(Op);
              if (Idx < kTgpTableSize) T[Idx] |= kEDCAluI32;
            }
            for (const IR::IROps Op : {
                     IR::IROps::OP_BFE, IR::IROps::OP_LOADMEM, IR::IROps::OP_WASMLOADMEM,
                     IR::IROps::OP_LOADMEMTSO, IR::IROps::OP_WASMLOADMEMTSO}) {
              const size_t Idx = static_cast<size_t>(Op);
              if (Idx < kTgpTableSize) T[Idx] |= kEDCSpecial;
            }
            return T;
          }();
          const size_t OpIdx = static_cast<size_t>(IROp->Op);
          const uint8_t DestCls = kEmitDestClass[OpIdx];
          if ((kTempGprMeta[OpIdx] & 0x10u) != 0u && (DestCls & kEDCClobber) == 0u) {
            const IR::PhysicalRegister DstReg(CodeNode);
            Context.SetKnownGPRConstant(DstReg, std::nullopt);
            bool ProvenZExt32 = false;
            if ((DestCls & kEDCAluI32) != 0u) {
              // Strict: ONLY i32Bit (NormalizeIntegerTop does NOT mask i8/i16).
              ProvenZExt32 = (IROp->Size == IR::OpSize::i32Bit);
            } else if ((DestCls & kEDCSpecial) != 0u) {
              switch (IROp->Op) {
              case IR::IROps::OP_BFE:
                ProvenZExt32 = (IR.GetOp<IR::IROp_Bfe>(CodeNode)->Width <= 32u);
                break;
              case IR::IROps::OP_LOADMEM:
                ProvenZExt32 = (IR.GetOp<IR::IROp_LoadMem>(CodeNode)->Class == IR::RegClass::GPR &&
                                IROp->Size <= IR::OpSize::i32Bit);
                break;
              case IR::IROps::OP_WASMLOADMEM:
                ProvenZExt32 = (IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode)->Class == IR::RegClass::GPR &&
                                IROp->Size <= IR::OpSize::i32Bit);
                break;
              case IR::IROps::OP_LOADMEMTSO:
                ProvenZExt32 = (IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode)->Class == IR::RegClass::GPR &&
                                IROp->Size <= IR::OpSize::i32Bit);
                break;
              case IR::IROps::OP_WASMLOADMEMTSO:
                ProvenZExt32 = (IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode)->Class == IR::RegClass::GPR &&
                                IROp->Size <= IR::OpSize::i32Bit);
                break;
              default:
                break;
              }
            }
            if (ProvenZExt32) {
              Context.SetKnownZeroExt32GPR(DstReg, true);
            }
          } else {
            Context.ClearKnownGPRConstants();
          }
          break;
        }
        }
      }
      if (HasDeferredSyscallR11 &&
          IROp->Op != IR::IROps::OP_SYSCALL && IROp->Op != IR::IROps::OP_WASMSYSCALL &&
          ((kTempGprMeta[static_cast<size_t>(IROp->Op)] & 0x10u) != 0u ||
           IROp->Op == IR::IROps::OP_STOREREGISTER)) {
        const IR::PhysicalRegister DstReg(CodeNode);
        if (DstReg.AsRegClass() == IR::RegClass::GPRFixed && DstReg.Reg == FEXCore::X86State::REG_R11) {
          Function.I64Const(0);
          Function.LocalSet(WasmMruWriteDeltaLocal);
        }
      }
      if (Context.HasMruPageCache || Context.HasHoistedStackPage) {
        UpdateRegBaseLocal(Context.RegBaseLocals, CodeNode, IROp);
      }
      return true;
    };

    auto OverlapsSpecialControl = [&](size_t K) noexcept -> bool {
      if (DeferredTail && (K == DeferredTail->CondJumpIdx ||
                           (!DeferredTail->IsSubAssign && DeferredTail->ShouldSkip(K)))) {
        return true;
      }
      if (DeferredCondTail && (K == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(K))) {
        return true;
      }
      if (DeferredReturnFlags && (K == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(K))) {
        return true;
      }
      if (DirectJumpTable && K == DirectJumpTable->TriggerIdx) {
        return true;
      }
      return false;
    };

    auto CanStart64BitSpan = [&](size_t Idx, const IR::IROp_Header* IROp) noexcept -> bool {
      switch (IROp->Op) {
      case IR::IROps::OP_LOADMEM:
      case IR::IROps::OP_WASMLOADMEM:
      case IR::IROps::OP_LOADMEMTSO:
      case IR::IROps::OP_WASMLOADMEMTSO:
      case IR::IROps::OP_STOREMEM:
      case IR::IROps::OP_STOREMEMTSO:
        break;
      default:
        return false;
      }
      if (Context.SawTerminator || Context.Span.Next != Context.Span.Count ||
          Context.GuestAddressSize != IR::OpSize::i64Bit || !Context.HasHoistedPageCache || Context.FastMem == nullptr ||
          Context.SkipStackPushUntil != nullptr || Context.SkipStackPopOps != 0) {
        return false;
      }
      if (OverlapsSpecialControl(Idx) || (Idx < DeadFlagSkip.size() && DeadFlagSkip[Idx]) ||
          (Idx < IsRmwPairedLoad.size() && IsRmwPairedLoad[Idx])) {
        return false;
      }
      const auto CheckLoad = [&](auto* Load, bool AllowFPRVec) noexcept {
        if (!Load->Addr.IsImmediate()) {
          return false;
        }
        if (Load->Class == IR::RegClass::GPR) {
          return true;
        }
        return AllowFPRVec && Load->Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i128Bit;
      };
      const auto CheckStore = [&](auto* Store, bool AllowFPRVec) noexcept {
        if (!Store->Addr.IsImmediate()) {
          return false;
        }
        if (Store->Class == IR::RegClass::GPR) {
          return true;
        }
        return AllowFPRVec && Store->Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i128Bit;
      };
      const IR::Ref CodeNode = BlockOps[Idx].first;
      switch (IROp->Op) {
      case IR::IROps::OP_LOADMEM: return CheckLoad(IR.GetOp<IR::IROp_LoadMem>(CodeNode), true);
      case IR::IROps::OP_WASMLOADMEM: return CheckLoad(IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode), true);
      case IR::IROps::OP_LOADMEMTSO: return CheckLoad(IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode), false);
      case IR::IROps::OP_WASMLOADMEMTSO: return CheckLoad(IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode), false);
      case IR::IROps::OP_STOREMEM: return CheckStore(IR.GetOp<IR::IROp_StoreMem>(CodeNode), true);
      case IR::IROps::OP_STOREMEMTSO: return CheckStore(IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode), false);
      default: return false;
      }
    };

#ifdef WAFEX_ENABLE_RO_DIAMOND_MRU
    if (ActiveMruRoDiamondPlan.has_value()) {
      if (BlockIndex == ActiveMruRoDiamondPlan->HeaderBlock + 1) {
        MruDiamondB1SavedDeadFlagSkip.assign(DeadFlagSkip.begin(), DeadFlagSkip.end());
      } else if (BlockIndex == ActiveMruRoDiamondPlan->HeaderBlock + 2) {
        MruDiamondB2SavedDeadFlagSkip.assign(DeadFlagSkip.begin(), DeadFlagSkip.end());
      } else if (BlockIndex == ActiveMruRoDiamondPlan->HeaderBlock + 3) {
        MruDiamondB3SavedDeadFlagSkip.assign(DeadFlagSkip.begin(), DeadFlagSkip.end());
      }
    }
#endif
    // H2-w326: Snapshot DeadFlagSkip BEFORE the hot pass mutates it via
    // producer/consumer fusions in EmitBlockOp, so MRU-miss cold tails
    // replay the exact pre-hot mask instead of dropping fused consumers.
    if (ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->HeaderBlock) {
      MruB0SavedDeadFlagSkip.assign(DeadFlagSkip.begin(), DeadFlagSkip.end());
    } else if (ActiveMruPlan.has_value() &&
               ActiveMruPlan->LastBlock > ActiveMruPlan->HeaderBlock &&
               BlockIndex == ActiveMruPlan->LastBlock) {
      MruB1SavedDeadFlagSkip.assign(DeadFlagSkip.begin(), DeadFlagSkip.end());
    }
    uint32_t PendingEntryColdReloadGPRMask =
      (BlockIndex == EntryBlockIndex && !ActiveMruPlan.has_value()) ? DeferredGPRDefBeforeUse : 0u;
    auto ClearPendingColdReload = [&](IR::Ref Node, const IR::IROp_Header* Header) {
      if (PendingEntryColdReloadGPRMask == 0u) return;
      if (((kTempGprMeta[static_cast<size_t>(Header->Op)] & 0x10u) != 0u ||
           Header->Op == IR::IROps::OP_STOREREGISTER) &&
          (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit)) {
        const IR::PhysicalRegister Dst(Node);
        if (Dst.AsRegClass() == IR::RegClass::GPRFixed && Dst.Reg < GuestGPRCount) {
          PendingEntryColdReloadGPRMask &= ~(1u << Dst.Reg);
        }
      }
    };
    const uint64_t ProfBlkT2 = PhaseProf ? PhaseProfileNowNs() : 0;
    if (PhaseProf) {
      PhaseProf->IrLiveAfterExtNs += ProfBlkT2 - ProfBlkT1;
      PhaseProf->IrBlockPrePassNs += ProfBlkT2 - ProfBlkT0;
    }
    const bool CanAny64BitSpan =
      BlockMemOpCount[BlockIndex] >= 2u &&
      Context.GuestAddressSize == IR::OpSize::i64Bit &&
      Context.HasHoistedPageCache && Context.FastMem != nullptr;
    const bool CanAnyMxcsrRun =
      HasSSEFloatFastPathOp && Context.HasHoistedDefaultMxcsr && !CheckTF &&
      Context.FastMem != nullptr && !(Context.SystemImports && Context.SystemImports->NativeFloatMath);
    // Z2 W580: L1-resident barrier table replacing 25-op || chain + out-of-line
    // IR::GetHasDest() in op_loop's ExtractZeroOffBase lookahead scan.
    static constexpr auto kSpanBaseBarrier = []() constexpr {
      std::array<uint8_t, kTgpTableSize> T {};
      for (const IR::IROps Op : {
               IR::IROps::OP_JUMP, IR::IROps::OP_CONDJUMP, IR::IROps::OP_EXITFUNCTION,
               IR::IROps::OP_THUNK, IR::IROps::OP_SYSCALL, IR::IROps::OP_WASMSYSCALL,
               IR::IROps::OP_CALLBACKRETURN, IR::IROps::OP_CONTEXTCLEAR,
               IR::IROps::OP_POP, IR::IROps::OP_POPTWO, IR::IROps::OP_PUSHTWO,
               IR::IROps::OP_LOADMEMPAIR, IR::IROps::OP_LOADCONTEXTPAIR, IR::IROps::OP_CASPAIR,
               IR::IROps::OP_DIV, IR::IROps::OP_UDIV, IR::IROps::OP_XGETBV, IR::IROps::OP_CPUID,
               IR::IROps::OP_MEMCPY, IR::IROps::OP_MEMSET,
               IR::IROps::OP_WASMREPMEMCPY32, IR::IROps::OP_WASMREPMEMSET32,
               IR::IROps::OP_STORECONTEXT, IR::IROps::OP_STORECONTEXTPAIR,
               IR::IROps::OP_STORECONTEXTINDEXED}) {
        const size_t Idx = static_cast<size_t>(Op);
        if (Idx < kTgpTableSize) {
          T[Idx] = 1u;
        }
      }
      return T;
    }();
    // Z2 W561: kSpanInvOpFlags hoisted above the BlockIndex loop.
    // Z2 W574: Hoist loop-invariant fast-path flags/sizes out of the hot op_loop
    // and defer IsKnownZeroExt32Wrapper to the non-constant OP_STOREREGISTER branch.
    const bool BlockFastOpOk =
      !DeferredTail && !DeferredCondTail && !DeferredReturnFlags && !ColdRetTail && !DirectJumpTable;
    const bool BlockFastStoreOk =
      !HasDeferredSyscallR11 && !(Context.HasMruPageCache || Context.HasHoistedStackPage) &&
      !ActiveMruPlan.has_value();
    const size_t OpLoopDeadSkipSz = DeadFlagSkip.size();
    const size_t OpLoopLiveAfterSz = LiveAfterGpr.size();
    const size_t BlockMruLoadIdx =
      (ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->LoadBlock)
        ? ActiveMruPlan->LoadIdx
        : ((ActiveMruPlan.has_value() && ActiveMruPlan->IsSplit && BlockIndex == ActiveMruPlan->LastBlock)
             ? ActiveMruPlan->B1LoadIdx
             : std::numeric_limits<size_t>::max());
    const bool BlockFastExitRipOk =
#if defined(WAFEX_SNAPSHOT_COMPILER)
      ((SystemImports.DirectFlatGuestMemory || memory_snapshot()) && !CheckTF);
#else
      (SystemImports.DirectFlatGuestMemory && !CheckTF);
#endif
    const bool BlockHasMruPlan = ActiveMruPlan.has_value();
    const size_t BlockOpsSz = BlockOps.size();
    for (size_t Idx = 0; Idx < BlockOpsSz; ++Idx) {
      const auto [CodeNode, IROp] = BlockOps[Idx];
      // Z2 W553: Skip the 5 pure no-op markers unconditionally in 1 L1 load
      // (covers DeferredTail/CondTail/ColdRet/DirectJT/float blocks too).
      if ((kPreScanOpFlags[static_cast<size_t>(IROp->Op)] & kOpFastIgnore) != 0u) {
        if (Context.SawTerminator) {
          break;
        }
        continue;
      }
      // Z2 W529: Real-ELF64 op_loop sub-profile showed 63.8% of visited ops are
      // `other` markers/inline constants. Fast-path guest-opcode RIP updates
      // and constants directly without entering EmitBlockOp.
      if (BlockFastOpOk && !Context.SawTerminator && Context.SkipStackPushUntil == nullptr &&
          Context.SkipStackPopOps == 0 && CoalescedNTCount <= 1 &&
          Context.VerifiedAlign16BaseKey == 0 && Context.FlushedF32XmmMask == 0) {
        switch (IROp->Op) {
        case IR::IROps::OP_GUESTOPCODE:
#if defined(WAFEX_SNAPSHOT_COMPILER)
          if (RepEntryFlagsBase == 0u && !PendingMaskedLoadDstLocal.has_value())
#endif
          {
            const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(CodeNode);
            Require(Marker != nullptr, "Wasm64 GuestOpcode marker missing payload");
            Context.CurrentGuestRIP =
              ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
            Context.PendingGuestRIP = true;
            if (Context.CurrentBlockSeenMarker) {
              ++Context.CurrentBlockCompletedInsns;
            }
            Context.CurrentBlockSeenMarker = true;
            continue;
          }
          break;
        case IR::IROps::OP_CONSTANT:
        case IR::IROps::OP_ENTRYPOINTOFFSET:
          if (!(Idx < OpLoopDeadSkipSz && DeadFlagSkip[Idx]) && Idx != BlockMruLoadIdx) {
            const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
            const uint64_t Mask = BitWidth == 64 ? ~uint64_t {0} : ((uint64_t {1} << BitWidth) - 1);
            const IR::PhysicalRegister DestReg(CodeNode);
            const uint64_t RawVal = (IROp->Op == IR::IROps::OP_CONSTANT)
              ? IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant
              : (GuestEntry + static_cast<uint64_t>(IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode)->Offset));
            const uint64_t Normalized = RawVal & Mask;
            Function.I64Const(std::bit_cast<int64_t>(Normalized));
            Function.LocalSet(LocalForRegister(DestReg));
            Context.SetKnownGPRConstant(DestReg, Normalized);
            ClearPendingColdReload(CodeNode, IROp);
            if (Context.VerifiedSpanValid || Context.VerifiedSpan2Valid || Context.CachedPageBaseValid) {
              const uint32_t DstRaw = DestReg.Raw;
              if (DstRaw != 0u) {
                if (Context.VerifiedSpanValid && Context.VerifiedSpanBaseRaw == DstRaw) {
                  Context.VerifiedSpanValid = false;
                  Context.VerifiedSpanBaseRaw = 0;
                  Context.VerifiedSpanDeltaLocal = UINT32_MAX;
                }
                if (Context.VerifiedSpan2Valid && Context.VerifiedSpan2BaseRaw == DstRaw) {
                  Context.VerifiedSpan2Valid = false;
                  Context.VerifiedSpan2BaseRaw = 0;
                  Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
                }
                if (Context.CachedPageBaseValid && Context.CachedPageBaseRaw == DstRaw) {
                  Context.CachedPageBaseRaw = 0;
                  Context.CachedPageBaseValid = false;
                }
              }
            }
            continue;
          }
          break;
        case IR::IROps::OP_STOREREGISTER:
          if (BlockFastStoreOk && !Context.PendingGuestRIP &&
              !(Idx < OpLoopDeadSkipSz && DeadFlagSkip[Idx]) &&
              IR::PhysicalRegister(CodeNode).AsRegClass() != IR::RegClass::FPRFixed
#if defined(WAFEX_SNAPSHOT_COMPILER)
              && !PendingMaskedLoadDstLocal.has_value()
#endif
          ) {
            const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(CodeNode);
            const auto ValueWrapper = Store->Value;
            const uint32_t SrcMask = CheckTF ? 0u : TempGPRMaskForWrapper(IR, ValueWrapper);
            Context.CurrentStoreValueDeadAfterOp =
              SrcMask != 0u && Idx < OpLoopLiveAfterSz &&
              (LiveAfterGpr[Idx] & SrcMask) == 0u;
            Context.Op_StoreRegister(CodeNode, IROp);
            Context.CurrentStoreValueDeadAfterOp = false;
            const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
            const uint64_t Mask = BitWidth == 64 ? ~uint64_t {0} : ((uint64_t {1} << BitWidth) - 1);
            const IR::PhysicalRegister DestReg(CodeNode);
            uint64_t Val = 0;
            if (Context.TryResolveConstantValue(ValueWrapper, Val)) {
              Context.SetKnownGPRConstant(DestReg, Val & Mask);
            } else {
              const bool SrcZExt32 =
                (IROp->Size == IR::OpSize::i32Bit) || Context.IsKnownZeroExt32Wrapper(ValueWrapper);
              const auto BasePage = Context.TryResolveReadOnlyBasePage(ValueWrapper);
              Context.SetKnownGPRConstant(DestReg, std::nullopt);
              Context.SetKnownReadOnlyBasePage(DestReg, BasePage);
              Context.SetKnownZeroExt32GPR(DestReg, SrcZExt32);
            }
            ClearPendingColdReload(CodeNode, IROp);
            if (Context.VerifiedSpanValid || Context.VerifiedSpan2Valid || Context.CachedPageBaseValid) {
              const uint32_t DstRaw = DestReg.Raw;
              if (DstRaw != 0u) {
                if (Context.VerifiedSpanValid && Context.VerifiedSpanBaseRaw == DstRaw) {
                  Context.VerifiedSpanValid = false;
                  Context.VerifiedSpanBaseRaw = 0;
                  Context.VerifiedSpanDeltaLocal = UINT32_MAX;
                }
                if (Context.VerifiedSpan2Valid && Context.VerifiedSpan2BaseRaw == DstRaw) {
                  Context.VerifiedSpan2Valid = false;
                  Context.VerifiedSpan2BaseRaw = 0;
                  Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
                }
                if (Context.CachedPageBaseValid && Context.CachedPageBaseRaw == DstRaw) {
                  Context.CachedPageBaseRaw = 0;
                  Context.CachedPageBaseValid = false;
                }
              }
            }
            continue;
          }
          break;
        case IR::IROps::OP_EXITFUNCTION:
          if (!BlockHasMruPlan && !(Idx < OpLoopDeadSkipSz && DeadFlagSkip[Idx]) &&
              (!Context.PendingGuestRIP || BlockFastExitRipOk)) {
            Context.Op_ExitFunction(CodeNode, IROp);
            if (Context.VerifiedSpanValid) {
              Context.VerifiedSpanValid = false;
              Context.VerifiedSpanBaseRaw = 0;
              Context.VerifiedSpanDeltaLocal = UINT32_MAX;
            }
            if (Context.VerifiedSpan2Valid) {
              Context.VerifiedSpan2Valid = false;
              Context.VerifiedSpan2BaseRaw = 0;
              Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
            }
            if (Context.CachedPageBaseValid) {
              Context.CachedPageBaseRaw = 0;
              Context.CachedPageBaseValid = false;
            }
            break;
          }
          break;
        default:
          break;
        }
        if (Context.SawTerminator) {
          break;
        }
      }
      Context.EntryColdReloadGPRMask = PendingEntryColdReloadGPRMask;
      // H2-w341 P0: Never run 64-bit WholeSpan planning/emission inside an active ZeroCallMru
      // hot block. WholeSpan's `Idx = *EndIdx; continue;` skips ZeroCallMruHasSnapshot (17683)
      // while subsequent ops still break to $miss, causing reachable Function.Unreachable()
      // traps (e.g. Z3 W190 glibc cc=976:0x545) and bypassing the 0-call MRU fast path.
      // C3-w182: Also admit acyclic multi-access non-stack / 2-base spans (e.g. py_json PyObject* fields).
      // H2-w355: Unconditionally hoist `(Base & ~WasmMemoryPageMask)` once when >=2
      // consecutive same-base (disp=0) LoadMem/StoreMem ops occur in this BB before
      // any def of Base or control-flow/call, eliminating redundant -4096 masks on
      // ProbeReadSpan/ProbeWriteSpan hit arms (e.g. libz deflate_ab78) with zero
      // stale-page risk even when a cold miss executes.
      if ((IROp->Op == IR::IROps::OP_LOADMEM || IROp->Op == IR::IROps::OP_WASMLOADMEM ||
           IROp->Op == IR::IROps::OP_STOREMEM) &&
          CanAny64BitSpan &&
          !Context.MruMissBreakDepth.has_value() && !Context.SawTerminator) {
        auto ExtractZeroOffBase = [&](IR::Ref Node, const IR::IROp_Header* H, uint32_t& OutRaw, uint32_t& OutLocal) -> bool {
          IR::OrderedNodeWrapper A {}, O {};
          if (H->Op == IR::IROps::OP_LOADMEM || H->Op == IR::IROps::OP_WASMLOADMEM) {
            const auto* M = IR.GetOp<IR::IROp_LoadMem>(Node);
            A = M->Addr; O = M->Offset;
          } else if (H->Op == IR::IROps::OP_STOREMEM) {
            const auto* M = IR.GetOp<IR::IROp_StoreMem>(Node);
            A = M->Addr; O = M->Offset;
          } else {
            return false;
          }
          if (!O.IsInvalid() || A.IsInvalid() || A.IsImmediate()) {
            return false;
          }
          const IR::PhysicalRegister R {IR.GetNode(A)};
          if (R.IsInvalid() || R.Raw == 0 ||
              (R.AsRegClass() != IR::RegClass::GPR && R.AsRegClass() != IR::RegClass::GPRFixed)) {
            return false;
          }
          OutRaw = R.Raw;
          OutLocal = LocalForRegister(R);
          return true;
        };
        uint32_t CurRaw = 0, CurLocal = 0;
        if (ExtractZeroOffBase(CodeNode, IROp, CurRaw, CurLocal) &&
            !(Context.CachedPageBaseValid && Context.CachedPageBaseRaw == CurRaw)) {
          uint32_t Hits = 1;
          for (size_t K = Idx + 1; K < BlockOpsSz; ++K) {
            const auto [KN, KH] = BlockOps[K];
            const size_t KOpIdx = static_cast<size_t>(KH->Op);
            if (kSpanBaseBarrier[KOpIdx] ||
                (((kTempGprMeta[KOpIdx] & 0x10u) != 0u || KH->Op == IR::IROps::OP_STOREREGISTER) &&
                 IR::PhysicalRegister(KN).Raw == CurRaw)) {
              break;
            }
            uint32_t KRaw = 0, KLocal = 0;
            if (ExtractZeroOffBase(KN, KH, KRaw, KLocal) && KRaw == CurRaw) {
              ++Hits;
              if (Hits >= 2) {
                break;
              }
            }
          }
          if (Hits >= 2) {
            const uint32_t Scratch = Function.AllocI64Scratch(Context.CachedPageMaskScratch);
            Function.LocalGet(CurLocal);
            Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
            Function.I64And();
            Function.LocalSet(Scratch);
            Context.CachedPageBaseRaw = CurRaw;
            Context.CachedPageBaseValid = true;
          }
        }
      }
      if (CanAny64BitSpan && !Context.MruMissBreakDepth.has_value() &&
          (BlockInLoop[BlockIndex] || Context.HasHoistedStackPage || Context.HasHoistedPageCache) &&
          CanStart64BitSpan(Idx, IROp)) {
        if (auto PlannedSpan = Plan64BitSpan(Context, CodeNode)) {
          bool SpanContainsRmwLoad = false;
          if (!IsRmwPairedLoad.empty() && Context.Span.LastNode != nullptr) {
            for (size_t K = Idx; K < BlockOps.size(); ++K) {
              if (K < IsRmwPairedLoad.size() && IsRmwPairedLoad[K]) {
                SpanContainsRmwLoad = true;
                break;
              }
              if (BlockOps[K].first == Context.Span.LastNode) {
                break;
              }
            }
          }
          const bool IsAcyclicStackSpan =
            PlannedSpan->Stream1.Count == 0 && PlannedSpan->Stream0.Count >= 2 &&
            PlannedSpan->Stream0.BaseLocal == Context.StackBaseLocal &&
            PlannedSpan->Stream0.IndexLocal == UINT32_MAX;
          // C3-w182: Permit acyclic non-stack single-base (>= 3 constant-offset ops) or
          // dual-base (>= 2 ops on each stream, e.g. dst+src PyObject*) spans via Emit64BitSpanProbe
          // (each stream preserves its own exact Read/Write permission & HostDelta).
          const bool IsAcyclicNonStackMultiSpan =
            PlannedSpan->Stream0.IndexLocal == UINT32_MAX &&
            ((PlannedSpan->Stream1.Count == 0 && PlannedSpan->Stream0.Count >= 3) ||
             (PlannedSpan->Stream1.Count >= 2 && PlannedSpan->Stream0.Count >= 2 &&
              PlannedSpan->Stream1.IndexLocal == UINT32_MAX));
          const bool AcyclicStackOnly =
            SpanContainsRmwLoad ||
            (!BlockInLoop[BlockIndex] && !IsAcyclicStackSpan && !IsAcyclicNonStackMultiSpan);
          if (AcyclicStackOnly) {
            Context.Span.Next = 0;
            Context.Span.Count = 0;
            Context.Span.ElidedAlignCount = 0;
            Context.Span.LastNode = nullptr;
            Context.Span.Mode = Wasm64::LoweringContext::MemorySpan::EmitMode::PerOp;
          }
          if (!AcyclicStackOnly && Context.Span.Next < Context.Span.Count && Context.Span.LastNode != nullptr) {
            std::optional<size_t> EndIdx;
            bool CleanRange = true;
            auto IsHeavyWholeSpanOp = [](IR::IROps Op) noexcept {
              switch (Op) {
              case IR::IROps::OP_VFADD:
              case IR::IROps::OP_VFSUB:
              case IR::IROps::OP_VFMUL:
              case IR::IROps::OP_VFDIV:
              case IR::IROps::OP_VFMLA:
              case IR::IROps::OP_VFMLS:
              case IR::IROps::OP_VFNMLA:
              case IR::IROps::OP_VFNMLS:
              case IR::IROps::OP_VFMLASCALARINSERT:
              case IR::IROps::OP_VFMLSSCALARINSERT:
              case IR::IROps::OP_VFNMLASCALARINSERT:
              case IR::IROps::OP_VFNMLSSCALARINSERT:
              case IR::IROps::OP_VFRECP:
              case IR::IROps::OP_VFRSQRT:
              case IR::IROps::OP_VFRECPSCALARINSERT:
              case IR::IROps::OP_VFRSQRTSCALARINSERT:
              case IR::IROps::OP_VFCMPEQ:
              case IR::IROps::OP_VFCMPNEQ:
              case IR::IROps::OP_VFCMPLT:
              case IR::IROps::OP_VFCMPGT:
              case IR::IROps::OP_VFCMPLE:
              case IR::IROps::OP_VFCMPORD:
              case IR::IROps::OP_VFCMPUNO:
              case IR::IROps::OP_VFMIN:
              case IR::IROps::OP_VFMAX:
              case IR::IROps::OP_VECTOR_STOF:
                return true;
              default:
                return false;
              }
            };
            for (size_t K = Idx; K < BlockOps.size(); ++K) {
              if (OverlapsSpecialControl(K) || IsHeavyWholeSpanOp(BlockOps[K].second->Op)) {
                CleanRange = false;
                break;
              }
              if (BlockOps[K].first == Context.Span.LastNode) {
                EndIdx = K;
                break;
              }
            }
            if (CleanRange && EndIdx.has_value()) {
              using EmitMode = Wasm64::LoweringContext::MemorySpan::EmitMode;
              const uint32_t SavedCount = Context.Span.Count;
              const uint64_t SavedGuestRIP = Context.CurrentGuestRIP;
              const bool SavedPendingGuestRIP = Context.PendingGuestRIP;
              const uint32_t SavedBlockCompletedInsns = Context.CurrentBlockCompletedInsns;
              const bool SavedBlockSeenMarker = Context.CurrentBlockSeenMarker;
              const auto SavedKnownGPRConstants = Context.KnownGPRConstants;
              const auto SavedKnownFixedGPRConstants = Context.KnownFixedGPRConstants;
              const auto SavedKnownReadOnlyBasePage = Context.KnownReadOnlyBasePage;
              const auto SavedKnownFixedReadOnlyBasePage = Context.KnownFixedReadOnlyBasePage;
              const uint32_t SavedKnownZeroExt32GPRMask = Context.KnownZeroExt32GPRMask;
              const uint32_t SavedKnownFixedZeroExt32GPRMask = Context.KnownFixedZeroExt32GPRMask;
              const uint64_t SavedFlushedF32XmmMask = Context.FlushedF32XmmMask;
              const bool SavedPendingCarryInvert = Context.PendingCarryInvert;
              const auto SavedRegBaseLocals = Context.RegBaseLocals;
              const auto SavedReadAliases = Function.SaveLocalReadAliases();

              // The slow and fast arms lower the same IR independently. A fused
              // producer marks its consumer skipped in DeadFlagSkip. Reusing those
              // marks in the fast arm can drop the consumer's register write.
              Scratch.SpanSkipSnapshot = DeadFlagSkip;
              const auto SavedNTConsumed = CoalescedNTConsumed;
              const auto SavedNTCount = CoalescedNTCount;

              Function.Block();
              const uint32_t DoneDepth = Function.CurrentControlDepth();
              Function.Block();
              const uint32_t FastDepth = Function.CurrentControlDepth();
              Function.Block();
              const uint32_t SlowDepth = Function.CurrentControlDepth();
              Emit64BitSpanProbe(Context, *PlannedSpan, SlowDepth);
              Require(Function.Br(Function.CurrentControlDepth() - FastDepth),
                      "Wasm64 whole-span probe could not branch to fast arm");
              Function.End();

              // Z2 W580: Reuse TLS skip-mask buffers and kTempGprMeta inside BuildSpanAlignSkipMask
              // (zero heap allocs and zero out-of-line GetRAArgs/GetHasDest calls per whole-span).
              thread_local fextl::vector<uint8_t> SlowAlignSkip;
              thread_local fextl::vector<uint8_t> FastAlignSkip;
              auto BuildSpanAlignSkipMask = [&](bool IsFastArm, fextl::vector<uint8_t>& SkipMask) {
                SkipMask.assign(BlockOpsSz, 0);
                auto IsXSaveTrigger = [&](IR::Ref Node) noexcept {
#if defined(WAFEX_SNAPSHOT_COMPILER)
                  for (const auto& XProbe : XSaveEntryProbes) {
                    if (XProbe.AfterNode && XProbe.TriggerNode == Node) {
                      return true;
                    }
                  }
#else
                  (void)Node;
#endif
                  return false;
                };
                auto IsPlainGPR = [](IR::PhysicalRegister R) noexcept {
                  return Wasm64::LoweringContext::SlotIndexForReg(R).has_value();
                };
                auto RegSlot = [](IR::PhysicalRegister R) noexcept -> int32_t {
                  if (const auto S = Wasm64::LoweringContext::SlotIndexForReg(R)) {
                    return static_cast<int32_t>(*S);
                  }
                  return -1;
                };
                auto OpReadsGPR = [&](size_t OpIdx, IR::PhysicalRegister Target) -> bool {
                  const auto [N, H] = BlockOps[OpIdx];
                  auto MatchW = [&](IR::OrderedNodeWrapper W) {
                    if (W.IsInvalid()) return false;
                    const auto R = PhysicalRegForValue(IR, W);
                    return R.has_value() && *R == Target;
                  };
                  switch (H->Op) {
                  case IR::IROps::OP_GUESTOPCODE:
                  case IR::IROps::OP_INLINECONSTANT:
                  case IR::IROps::OP_CONSTANT:
                  case IR::IROps::OP_INVALIDATEFLAGS:
                  case IR::IROps::OP_CARRYINVERT:
                    return false;
                  case IR::IROps::OP_WASMCHECKALIGNMENT:
                    return MatchW(IR.GetOp<IR::IROp_WasmCheckAlignment>(N)->Addr);
                  case IR::IROps::OP_LOADMEM: {
                    const auto* L = IR.GetOp<IR::IROp_LoadMem>(N);
                    return MatchW(L->Addr) || MatchW(L->Offset);
                  }
                  case IR::IROps::OP_WASMLOADMEM: {
                    const auto* L = IR.GetOp<IR::IROp_WasmLoadMem>(N);
                    return MatchW(L->Addr) || MatchW(L->Offset);
                  }
                  case IR::IROps::OP_LOADMEMTSO: {
                    const auto* L = IR.GetOp<IR::IROp_LoadMemTSO>(N);
                    return MatchW(L->Addr) || MatchW(L->Offset);
                  }
                  case IR::IROps::OP_WASMLOADMEMTSO: {
                    const auto* L = IR.GetOp<IR::IROp_WasmLoadMemTSO>(N);
                    return MatchW(L->Addr) || MatchW(L->Offset);
                  }
                  case IR::IROps::OP_STOREMEM: {
                    const auto* S = IR.GetOp<IR::IROp_StoreMem>(N);
                    return MatchW(S->Addr) || MatchW(S->Offset) || MatchW(S->Value);
                  }
                  case IR::IROps::OP_STOREMEMTSO: {
                    const auto* S = IR.GetOp<IR::IROp_StoreMemTSO>(N);
                    return MatchW(S->Addr) || MatchW(S->Offset) || MatchW(S->Value);
                  }
                  case IR::IROps::OP_ADD:
                  case IR::IROps::OP_SUB: {
                    const auto* A = IR.GetOp<IR::IROp_Add>(N);
                    return MatchW(A->Src1) || MatchW(A->Src2);
                  }
                  default: {
                    const uint8_t NumArgs = static_cast<uint8_t>(kTempGprMeta[static_cast<size_t>(H->Op)] & 0x0Fu);
                    for (uint8_t A = 0; A < NumArgs; ++A) {
                      if (MatchW(H->Args[A])) {
                        return true;
                      }
                    }
                    // Conservative for non-trivial ops that might read GPRs implicitly
                    if (H->Op == IR::IROps::OP_LOADMEMPAIR || H->Op == IR::IROps::OP_STOREMEMPAIR ||
                        H->Op == IR::IROps::OP_CAS || H->Op == IR::IROps::OP_CASPAIR) {
                      return true;
                    }
                    return false;
                  }
                  }
                };
                auto IsProdDeadAfter = [&](size_t ProdIdx, size_t CheckIdx, IR::PhysicalRegister DstReg) -> bool {
                  if (ProdIdx >= *EndIdx || CheckIdx > *EndIdx || ProdIdx >= CheckIdx) {
                    return false;
                  }
                  for (size_t P = ProdIdx + 1; P < CheckIdx; ++P) {
                    if (SkipMask[P]) continue;
                    if (OpReadsGPR(P, DstReg)) return false;
                    const auto [PN, PH] = BlockOps[P];
                    if (((kTempGprMeta[static_cast<size_t>(PH->Op)] & 0x10u) != 0u ||
                         PH->Op == IR::IROps::OP_STOREREGISTER) &&
                        IR::PhysicalRegister(PN) == DstReg) {
                      return false;
                    }
                  }
                  for (size_t P = CheckIdx + 1; P <= *EndIdx; ++P) {
                    if (SkipMask[P]) continue;
                    if (OpReadsGPR(P, DstReg)) return false;
                    const auto [PN, PH] = BlockOps[P];
                    if (((kTempGprMeta[static_cast<size_t>(PH->Op)] & 0x10u) != 0u ||
                         PH->Op == IR::IROps::OP_STOREREGISTER) &&
                        IR::PhysicalRegister(PN) == DstReg) {
                      return true;
                    }
                  }
                  const uint32_t DstBit = TempGPRBit(DstReg);
                  return DstBit != 0 && *EndIdx < LiveAfterGpr.size() && (LiveAfterGpr[*EndIdx] & DstBit) == 0;
                };
                struct AlignProducer {
                  bool Valid = false;
                  uint32_t BaseLocal = 0;
                  int64_t Off = 0;
                  size_t ProdIdx = 0;
                  IR::PhysicalRegister DstReg {IR::RegClass::Invalid, 0};
                };
                std::array<AlignProducer, GuestGPRCount + Wasm64AllocatedGPRCount> Producers {};
                struct VerifiedAlign {
                  uint32_t Local {};
                  uint32_t Align {};
                };
                std::array<VerifiedAlign, 8> Verified {};
                uint32_t VerifiedCount = 0;
                auto RecordVerified = [&](uint32_t BaseLocal, uint32_t Align) {
                  for (uint32_t V = 0; V < VerifiedCount; ++V) {
                    if (Verified[V].Local == BaseLocal) {
                      if (Align > Verified[V].Align) Verified[V].Align = Align;
                      return;
                    }
                  }
                  if (VerifiedCount < Verified.size()) {
                    Verified[VerifiedCount++] = {BaseLocal, Align};
                  }
                };
                auto IsProven = [&](uint32_t BaseLocal, int64_t Off, uint32_t Align) noexcept {
                  if ((static_cast<uint64_t>(Off) & (static_cast<uint64_t>(Align) - 1u)) != 0) {
                    return false;
                  }
                  for (uint32_t V = 0; V < VerifiedCount; ++V) {
                    if (Verified[V].Local == BaseLocal && Verified[V].Align >= Align) {
                      return true;
                    }
                  }
                  return false;
                };
                // Seed Verified from OP_WASMCHECKALIGNMENT immediately preceding Idx
                // (e.g. H1-w295a hoisted movdqa [rsi] check right before the span).
                for (ssize_t P = static_cast<ssize_t>(Idx) - 1; P >= 0; --P) {
                  const auto [PN, PH] = BlockOps[static_cast<size_t>(P)];
                  if (PH->Op == IR::IROps::OP_GUESTOPCODE || PH->Op == IR::IROps::OP_INLINECONSTANT ||
                      PH->Op == IR::IROps::OP_CONSTANT || PH->Op == IR::IROps::OP_INVALIDATEFLAGS ||
                      PH->Op == IR::IROps::OP_STOREPF || PH->Op == IR::IROps::OP_STOREAF ||
                      PH->Op == IR::IROps::OP_STORENZCV || PH->Op == IR::IROps::OP_CARRYINVERT ||
                      PH->Op == IR::IROps::OP_PREFETCH) {
                    continue;
                  }
                  if (PH->Op == IR::IROps::OP_WASMCHECKALIGNMENT) {
                    const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(PN);
                    if (Al != nullptr && Al->Alignment > 1 && !Al->Addr.IsInvalid()) {
                      if (const auto AR = PhysicalRegForValue(IR, Al->Addr); AR.has_value() && IsPlainGPR(*AR)) {
                        RecordVerified(LocalForRegister(*AR), Al->Alignment);
                      }
                    }
                    continue;
                  }
                  break;
                }
                auto InvalidateReg = [&](IR::PhysicalRegister DstReg) {
                  if (!IsPlainGPR(DstReg)) {
                    return;
                  }
                  const uint32_t DstLocal = LocalForRegister(DstReg);
                  uint32_t W = 0;
                  for (uint32_t V = 0; V < VerifiedCount; ++V) {
                    if (Verified[V].Local != DstLocal) {
                      Verified[W++] = Verified[V];
                    }
                  }
                  VerifiedCount = W;
                  const int32_t Slot = RegSlot(DstReg);
                  if (Slot >= 0) {
                    Producers[Slot].Valid = false;
                  }
                  for (auto& Pr : Producers) {
                    if (Pr.Valid && Pr.BaseLocal == DstLocal) {
                      Pr.Valid = false;
                    }
                  }
                };
                for (size_t K = Idx; K <= *EndIdx; ++K) {
                  const auto [KNode, KH] = BlockOps[K];
                  if (KH->Op == IR::IROps::OP_WASMCHECKALIGNMENT) {
                    const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(KNode);
                    bool HasAddr = false;
                    uint32_t BaseLocal = 0;
                    int64_t Off = 0;
                    bool HasProd = false;
                    size_t ProdIdx = BlockOps.size();
                    IR::PhysicalRegister ProdDst {IR::RegClass::Invalid, 0};
                    if (Al != nullptr && Al->Alignment > 1 && !Al->Addr.IsInvalid()) {
                      if (const auto AR = PhysicalRegForValue(IR, Al->Addr); AR.has_value() && IsPlainGPR(*AR)) {
                        const int32_t Slot = RegSlot(*AR);
                        if (Slot >= 0 && Producers[Slot].Valid) {
                          HasAddr = true;
                          BaseLocal = Producers[Slot].BaseLocal;
                          Off = Producers[Slot].Off;
                          HasProd = true;
                          ProdIdx = Producers[Slot].ProdIdx;
                          ProdDst = Producers[Slot].DstReg;
                        } else {
                          HasAddr = true;
                          BaseLocal = LocalForRegister(*AR);
                          Off = 0;
                        }
                      }
                    }
                    if (IsFastArm && Context.Span.IsElidedAlignNode(KNode)) {
                      if (HasProd && !IsXSaveTrigger(KNode) && IsProdDeadAfter(ProdIdx, K, ProdDst)) {
                        SkipMask[ProdIdx] = 1;
                      }
                      continue;
                    }
                    if (!HasAddr || IsXSaveTrigger(KNode)) {
                      continue;
                    }
                    if (IsProven(BaseLocal, Off, Al->Alignment)) {
                      SkipMask[K] = 1;
                      if (HasProd && IsProdDeadAfter(ProdIdx, K, ProdDst)) {
                        SkipMask[ProdIdx] = 1;
                      }
                    } else if ((static_cast<uint64_t>(Off) & (static_cast<uint64_t>(Al->Alignment) - 1u)) == 0) {
                      RecordVerified(BaseLocal, Al->Alignment);
                    }
                    continue;
                  }
                  if (KH->Op == IR::IROps::OP_LOADMEMPAIR || KH->Op == IR::IROps::OP_CASPAIR) {
                    VerifiedCount = 0;
                    for (auto& Pr : Producers) Pr.Valid = false;
                    continue;
                  }
                  if (KH->Op == IR::IROps::OP_ADD || KH->Op == IR::IROps::OP_SUB) {
                    const IR::PhysicalRegister DstReg(KNode);
                    InvalidateReg(DstReg);
                    if (KH->Size == IR::OpSize::i64Bit && IsPlainGPR(DstReg)) {
                      const IR::OrderedNodeWrapper S1 = (KH->Op == IR::IROps::OP_ADD)
                        ? IR.GetOp<IR::IROp_Add>(KNode)->Src1 : IR.GetOp<IR::IROp_Sub>(KNode)->Src1;
                      const IR::OrderedNodeWrapper S2 = (KH->Op == IR::IROps::OP_ADD)
                        ? IR.GetOp<IR::IROp_Add>(KNode)->Src2 : IR.GetOp<IR::IROp_Sub>(KNode)->Src2;
                      uint64_t C = 0;
                      const auto BaseR = PhysicalRegForValue(IR, S1);
                      if (BaseR.has_value() && IsPlainGPR(*BaseR) && !(*BaseR == DstReg) &&
                          Context.TryResolveConstantValue(S2, C)) {
                        const int64_t SignedC = (KH->Op == IR::IROps::OP_ADD)
                          ? std::bit_cast<int64_t>(C) : -std::bit_cast<int64_t>(C);
                        const int32_t Slot = RegSlot(DstReg);
                        if (Slot >= 0) {
                          Producers[Slot] = {true, LocalForRegister(*BaseR), SignedC, K, DstReg};
                        }
                      }
                    }
                    continue;
                  }
                  if ((kTempGprMeta[static_cast<size_t>(KH->Op)] & 0x10u) != 0u ||
                      KH->Op == IR::IROps::OP_STOREREGISTER) {
                    InvalidateReg(IR::PhysicalRegister(KNode));
                  }
                }
              };
              BuildSpanAlignSkipMask(false, SlowAlignSkip);
              BuildSpanAlignSkipMask(true, FastAlignSkip);

              Context.Span.Mode = EmitMode::Slow;
              Context.Span.Next = 0;
              Context.HasLastSnapshotLocation = false;
              const uint32_t SavedPendingColdReload = PendingEntryColdReloadGPRMask;
              for (size_t K = Idx; K <= *EndIdx; ++K) {
                if (K < SlowAlignSkip.size() && SlowAlignSkip[K]) {
                  continue;
                }
                Context.EntryColdReloadGPRMask = PendingEntryColdReloadGPRMask;
                EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
                ClearPendingColdReload(BlockOps[K].first, BlockOps[K].second);
              }
              PendingEntryColdReloadGPRMask = SavedPendingColdReload;
              Context.HasLastSnapshotLocation = false;
              Require(Context.Span.Next == SavedCount, "Wasm64 whole-span slow arm did not consume all span ops");
              Require(Function.Br(Function.CurrentControlDepth() - DoneDepth),
                      "Wasm64 whole-span slow arm could not branch to done");
              Function.End();

              Context.CurrentGuestRIP = SavedGuestRIP;
              Context.PendingGuestRIP = SavedPendingGuestRIP;
              Context.CurrentBlockCompletedInsns = SavedBlockCompletedInsns;
              Context.CurrentBlockSeenMarker = SavedBlockSeenMarker;
              Context.KnownGPRConstants = SavedKnownGPRConstants;
              Context.KnownFixedGPRConstants = SavedKnownFixedGPRConstants;
              Context.KnownReadOnlyBasePage = SavedKnownReadOnlyBasePage;
              Context.KnownFixedReadOnlyBasePage = SavedKnownFixedReadOnlyBasePage;
              Context.KnownZeroExt32GPRMask = SavedKnownZeroExt32GPRMask;
              Context.KnownFixedZeroExt32GPRMask = SavedKnownFixedZeroExt32GPRMask;
              Context.FlushedF32XmmMask = SavedFlushedF32XmmMask;
              Context.PendingCarryInvert = SavedPendingCarryInvert;
              Context.RegBaseLocals = SavedRegBaseLocals;
              Function.RestoreLocalReadAliases(SavedReadAliases);
              DeadFlagSkip.swap(Scratch.SpanSkipSnapshot);
              CoalescedNTConsumed = SavedNTConsumed;
              CoalescedNTCount = SavedNTCount;
              Context.Span.Mode = EmitMode::Fast;
              Context.Span.Next = 0;
              Context.DeferredFastSpanGuestRIP = false;
              // C1-w155: in w32 mode, cache Stream0 host pointer as i32 ONCE for the
              // whole EmitMode::Fast span (no EmitInlineTLBCheckToMiss runs inside Fast).
              if (SystemImports.UseMem32Table32) {
                Function.LocalGet(WasmMemFastPtrLocal);
                Function.I32WrapI64();
                Function.LocalSet(WasmMemFastPtr32Local);
                Context.Span.Stream0Ptr32Valid = true;
              }
              for (size_t K = Idx; K <= *EndIdx; ++K) {
                if (K < FastAlignSkip.size() && FastAlignSkip[K]) {
                  continue;
                }
                Context.EntryColdReloadGPRMask = PendingEntryColdReloadGPRMask;
                EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
                ClearPendingColdReload(BlockOps[K].first, BlockOps[K].second);
              }
              Require(Context.Span.Next == SavedCount, "Wasm64 whole-span fast arm did not consume all span ops");
              Context.Span.Stream0Ptr32Valid = false;
              Function.End();

              Context.Span.Mode = EmitMode::PerOp;
              if (Context.DeferredFastSpanGuestRIP) {
                Context.EmitPendingGuestRIP();
                Context.PendingGuestRIP = false;
              }
              Context.Span.Next = SavedCount;
              Context.Span.ElidedAlignCount = 0;
              Context.Span.LastNode = nullptr;
              Idx = *EndIdx;
              continue;
            }
            if (Context.Span.ElidedAlignCount > 0) {
              Context.Span.Next = 0;
              Context.Span.Count = 0;
              Context.Span.ElidedAlignCount = 0;
              Context.Span.LastNode = nullptr;
              Context.Span.Stream0Ptr32Valid = false;
              Context.Span.Mode = Wasm64::LoweringContext::MemorySpan::EmitMode::PerOp;
            } else {
              Emit64BitSpanProbe(Context, *PlannedSpan, std::nullopt);
              Context.Span.Mode = Wasm64::LoweringContext::MemorySpan::EmitMode::PerOp;
              // C3-w175: In w32 EmitMode::PerOp, wrap Stream0 host ptr ONCE for all span ops.
              // EmitSlow() re-zeroes WasmMemFastPtrLocal so EmitFast() never observes a stale ptr32.
              if (SystemImports.UseMem32Table32 && Context.Span.Count > 0) {
                Function.LocalGet(WasmMemFastPtrLocal);
                Function.I32WrapI64();
                Function.LocalSet(WasmMemFastPtr32Local);
                Context.Span.Stream0Ptr32Valid = true;
              }
            }
          }
        }
      }
      if (ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->LoadBlock &&
          Idx == ActiveMruPlan->LoadIdx && !ZeroCallMruHasSnapshot) {
        ZeroCallMruHasSnapshot = true;
        MruB0SnapGuestRIP = Context.CurrentGuestRIP;
        MruB0SnapPendingRIP = Context.PendingGuestRIP;
        MruB0SnapCompletedInsns = Context.CurrentBlockCompletedInsns;
        MruB0SnapSeenMarker = Context.CurrentBlockSeenMarker;
        MruB0SnapPendingCarryInvert = Context.PendingCarryInvert;
        MruB0SnapRegBaseLocals = Context.RegBaseLocals;
        MruB0SnapReadAliases = Function.SaveLocalReadAliases();
      } else if (ActiveMruPlan.has_value() && ActiveMruPlan->IsSplit &&
                 BlockIndex == ActiveMruPlan->LastBlock &&
                 Idx == ActiveMruPlan->B1LoadIdx && !ZeroCallMruB1HasSnapshot) {
        ZeroCallMruB1HasSnapshot = true;
        MruB1SnapGuestRIP = Context.CurrentGuestRIP;
        MruB1SnapPendingRIP = Context.PendingGuestRIP;
        MruB1SnapCompletedInsns = Context.CurrentBlockCompletedInsns;
        MruB1SnapSeenMarker = Context.CurrentBlockSeenMarker;
        MruB1SnapPendingCarryInvert = Context.PendingCarryInvert;
        MruB1SnapRegBaseLocals = Context.RegBaseLocals;
        MruB1SnapReadAliases = Function.SaveLocalReadAliases();
      }
      Context.EntryColdReloadGPRMask = PendingEntryColdReloadGPRMask;
      // H2-w352: Hoist the 3-way MXCSR (0x1F80 / 0x9FC0 / slow) check over any
      // contiguous pure f32x4 run of length >= 2 (e.g. Embree 0x6d0924 runs [3,5,11,15]
      // -> eliminates 30/39 per-op diamonds with zero #PF or #XM semantic change).
      if (CanAnyMxcsrRun && Context.ForcedMxcsrRunMode == 0 &&
          !Context.MruMissBreakDepth.has_value() && !Context.SawTerminator &&
          Context.EmitColdEdgeFlagReplay == nullptr) {
        auto IsHoistableF32Op = [](const IR::IROp_Header* H) noexcept -> bool {
          if (H->Size != IR::OpSize::i128Bit || H->ElementSize != IR::OpSize::i32Bit) {
            return false;
          }
          switch (H->Op) {
          case IR::IROps::OP_VFADD:
          case IR::IROps::OP_VFSUB:
          case IR::IROps::OP_VFMUL:
          case IR::IROps::OP_VFDIV:
          case IR::IROps::OP_VFSQRT:
            return true;
          default:
            return false;
          }
        };
        if (IsHoistableF32Op(IROp) && !(Idx < DeadFlagSkip.size() && DeadFlagSkip[Idx])) {
          size_t EndIdx = Idx;
          size_t FpCount = 1;
          for (size_t K = Idx + 1; K < BlockOps.size(); ++K) {
            if (K < DeadFlagSkip.size() && DeadFlagSkip[K]) {
              break;
            }
            const IR::IROp_Header* H = BlockOps[K].second;
            if (IsHoistableF32Op(H)) {
              EndIdx = K;
              ++FpCount;
            } else if (H->Op == IR::IROps::OP_GUESTOPCODE ||
                       H->Op == IR::IROps::OP_CONSTANT ||
                       H->Op == IR::IROps::OP_INLINECONSTANT ||
                       H->Op == IR::IROps::OP_VZIP ||
                       H->Op == IR::IROps::OP_VZIP2 ||
                       H->Op == IR::IROps::OP_VUNZIP ||
                       H->Op == IR::IROps::OP_VUNZIP2 ||
                       H->Op == IR::IROps::OP_VTRN ||
                       H->Op == IR::IROps::OP_VTRN2 ||
                       H->Op == IR::IROps::OP_VREV32 ||
                       H->Op == IR::IROps::OP_VREV64 ||
                       H->Op == IR::IROps::OP_VEXTR ||
                       H->Op == IR::IROps::OP_VAND ||
                       H->Op == IR::IROps::OP_VOR ||
                       H->Op == IR::IROps::OP_VXOR ||
                       H->Op == IR::IROps::OP_VNOT ||
                       H->Op == IR::IROps::OP_VBSL) {
              // H3-w294: Pure register-only MXCSR-independent ops never fault
              // or touch MXCSR; bridge across them so adjacent f32x4 runs share
              // one hoisted 0x1F80/0x9FC0 dispatch (EndIdx stays at last FP op).
              continue;
            } else {
              break;
            }
          }
          if (FpCount >= 2) {
            const uint64_t EntryFlushedMask = Context.FlushedF32XmmMask;
            const uint64_t SavedRIP = Context.CurrentGuestRIP;
            const bool SavedPendingRIP = Context.PendingGuestRIP;
            const uint32_t SavedCompleted = Context.CurrentBlockCompletedInsns;
            const bool SavedSeenMarker = Context.CurrentBlockSeenMarker;
            uint64_t PostMode1Mask = EntryFlushedMask;
            uint64_t Post9FC0Mask = EntryFlushedMask;
            uint64_t PostMode3Mask = EntryFlushedMask;
            auto RestoreRunMeta = [&]() {
              Context.FlushedF32XmmMask = EntryFlushedMask;
              Context.CurrentGuestRIP = SavedRIP;
              Context.PendingGuestRIP = SavedPendingRIP;
              Context.CurrentBlockCompletedInsns = SavedCompleted;
              Context.CurrentBlockSeenMarker = SavedSeenMarker;
            };
            auto EmitRunBody = [&](uint8_t Mode) {
              Function.ClearAllLocalReadAliases();
              Context.ForcedMxcsrRunMode = Mode;
              for (size_t K = Idx; K <= EndIdx; ++K) {
                (void)EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
              }
              Context.ForcedMxcsrRunMode = 0;
              Function.ClearAllLocalReadAliases();
            };
            Function.LocalGet(WasmDefaultMxcsrLocal);
            Function.I32WrapI64();
            Function.I32Const(1);
            Function.I32Eq();
            Function.IfLikely();
            RestoreRunMeta();
            EmitRunBody(1);
            PostMode1Mask = Context.FlushedF32XmmMask;
            Function.Else();
            Wasm64::EmitCheckFtzDazMXCSR(Context);
            Function.IfLikely();
            RestoreRunMeta();
            EmitRunBody(2);
            Post9FC0Mask = Context.FlushedF32XmmMask;
            Function.Else();
            RestoreRunMeta();
            EmitRunBody(3);
            PostMode3Mask = Context.FlushedF32XmmMask;
            Function.End();
            Function.End();
            Context.FlushedF32XmmMask = PostMode1Mask & Post9FC0Mask & PostMode3Mask;
            Idx = EndIdx;
            continue;
          }
        }
      }
      const bool KeepGoing = EmitBlockOp(Idx, CodeNode, IROp);
      ClearPendingColdReload(CodeNode, IROp);
      if (Context.VerifiedSpanValid || Context.VerifiedSpan2Valid || Context.CachedPageBaseValid) {
        const uint8_t InvF = kSpanInvOpFlags[static_cast<size_t>(IROp->Op)];
        if (InvF != 0u) {
          bool InvalidateAll = (InvF & kInvAll) != 0u;
          uint32_t DefRaw[3] {};
          uint32_t DefCount = 0;
          if (!InvalidateAll && (InvF & kInvSpecial) != 0u) {
            auto AddDefWrapper = [&](IR::OrderedNodeWrapper W) noexcept {
              if (W.IsInvalid()) {
                return;
              }
              if (!W.IsImmediate()) {
                const auto* H = IR.GetOp<IR::IROp_Header>(W);
                if (H->Op == IR::IROps::OP_INLINECONSTANT || H->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
                  return;
                }
              }
              const IR::PhysicalRegister R = W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
              if (!R.IsInvalid() && R.Raw != 0u) {
                if (DefCount < 3u) {
                  DefRaw[DefCount++] = R.Raw;
                } else {
                  InvalidateAll = true;
                }
              }
            };
            switch (IROp->Op) {
            case IR::IROps::OP_STORECONTEXT: {
              const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
              const uint64_t Bytes = ContextAccessBytes(IROp->Size);
              constexpr uint64_t GPRBegin = offsetof(FEXCore::Core::CPUState, gregs[0]);
              constexpr uint64_t GPREnd = offsetof(FEXCore::Core::CPUState, gregs[16]);
              if (Store->Offset < GPREnd && static_cast<uint64_t>(Store->Offset) + Bytes > GPRBegin) {
                InvalidateAll = true;
              }
              break;
            }
            case IR::IROps::OP_PUSHTWO:
              AddDefWrapper(IR.GetOp<IR::IROp_PushTwo>(CodeNode)->Addr);
              break;
            case IR::IROps::OP_POP: {
              const auto* Pop = IR.GetOp<IR::IROp_Pop>(CodeNode);
              AddDefWrapper(Pop->InoutAddr);
              AddDefWrapper(Pop->OutValue);
              break;
            }
            case IR::IROps::OP_POPTWO: {
              const auto* Pop = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
              AddDefWrapper(Pop->InoutAddr);
              AddDefWrapper(Pop->OutValue1);
              AddDefWrapper(Pop->OutValue2);
              break;
            }
            case IR::IROps::OP_CASPAIR: {
              const auto* Cas = IR.GetOp<IR::IROp_CASPair>(CodeNode);
              AddDefWrapper(Cas->OutLo);
              AddDefWrapper(Cas->OutHi);
              break;
            }
            case IR::IROps::OP_LOADMEMPAIR: {
              const auto* Pair = IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
              AddDefWrapper(Pair->OutValue1);
              AddDefWrapper(Pair->OutValue2);
              break;
            }
            case IR::IROps::OP_LOADCONTEXTPAIR: {
              const auto* Pair = IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
              AddDefWrapper(Pair->OutValue1);
              AddDefWrapper(Pair->OutValue2);
              break;
            }
            case IR::IROps::OP_DIV: {
              const auto* Div = IR.GetOp<IR::IROp_Div>(CodeNode);
              AddDefWrapper(Div->OutQuotient);
              AddDefWrapper(Div->OutRemainder);
              break;
            }
            case IR::IROps::OP_UDIV: {
              const auto* Div = IR.GetOp<IR::IROp_UDiv>(CodeNode);
              AddDefWrapper(Div->OutQuotient);
              AddDefWrapper(Div->OutRemainder);
              break;
            }
            case IR::IROps::OP_XGETBV: {
              const auto* Xgb = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
              AddDefWrapper(Xgb->OutEAX);
              AddDefWrapper(Xgb->OutEDX);
              break;
            }
            default:
              break;
            }
          }
          if (!InvalidateAll && (InvF & kInvHasDest) != 0u) {
            const uint32_t DstRaw = IR::PhysicalRegister(CodeNode).Raw;
            if (DstRaw != 0u) {
              if (DefCount < 3u) {
                DefRaw[DefCount++] = DstRaw;
              } else {
                InvalidateAll = true;
              }
            }
          }
          if (InvalidateAll || DefCount > 0u) {
            auto MatchesDef = [&](uint32_t BaseRaw) noexcept {
              if (InvalidateAll) {
                return true;
              }
              for (uint32_t I = 0; I < DefCount; ++I) {
                if (DefRaw[I] == BaseRaw) {
                  return true;
                }
              }
              return false;
            };
            if (Context.VerifiedSpanValid && MatchesDef(Context.VerifiedSpanBaseRaw)) {
              Context.VerifiedSpanValid = false;
              Context.VerifiedSpanBaseRaw = 0;
              Context.VerifiedSpanDeltaLocal = UINT32_MAX;
            }
            if (Context.VerifiedSpan2Valid && MatchesDef(Context.VerifiedSpan2BaseRaw)) {
              Context.VerifiedSpan2Valid = false;
              Context.VerifiedSpan2BaseRaw = 0;
              Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
            }
            if (Context.CachedPageBaseValid && MatchesDef(Context.CachedPageBaseRaw)) {
              Context.CachedPageBaseRaw = 0;
              Context.CachedPageBaseValid = false;
            }
          }
        }
      }
      if (!KeepGoing) {
        break;
      }
    }
    if (PhaseProf) {
      PhaseProf->IrEmitOpLoopNs += PhaseProfileNowNs() - ProfBlkT2;
    }
    Context.EntryColdReloadGPRMask = 0u;
    Function.ClearAllLocalReadAliases();
    Function.ClearConsumeDeadLocal();
    Context.CurrentStoreValueDeadAfterOp = false;
    Context.Span.Stream0Ptr32Valid = false;

    Require(Context.SawTerminator, "Wasm64 IR block {} has no supported terminator", Block.Header->ID);
    if (ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->HeaderBlock &&
        ActiveMruPlan->LastBlock > ActiveMruPlan->HeaderBlock &&
        ActiveMruPlan->LoadBlock == ActiveMruPlan->HeaderBlock) {
      MruB0SavedOps.assign(BlockOps.begin(), BlockOps.end());
      MruB0SavedDeadFlagDowngrade.assign(DeadFlagDowngrade.begin(), DeadFlagDowngrade.end());
      MruB0SavedDeferredCondTail = DeferredCondTail;
      MruB0SavedColdLoadFlagReplays.assign(ColdLoadFlagReplays.begin(), ColdLoadFlagReplays.end());
      MruB0SavedColdEdgeReplayMasks.assign(ColdEdgeReplayMasks.begin(), ColdEdgeReplayMasks.end());
      MruB0SavedElideExtLoad.assign(ElideExtLoad.begin(), ElideExtLoad.end());
      MruB0SavedFusedNZCVSelects.assign(FusedNZCVSelects.begin(), FusedNZCVSelects.end());
      MruB0SavedLiveAfterGpr.assign(LiveAfterGpr.begin(), LiveAfterGpr.end());
    }
    if (ActiveMruPlan.has_value() && BlockIndex == ActiveMruPlan->LastBlock) {
      const ZeroCallMruLoopPlan Plan = *ActiveMruPlan;
      const uint32_t ExtraOuterUnused = (Plan.LastBlock > Plan.HeaderBlock) ? 1u : 0u;
      Function.End(); // $inner
      Function.End(); // $miss
      Context.MruMissBreakDepth = std::nullopt;
      Context.MruMissBreakEmitted = nullptr;
      Context.DispatchLoopDepth = ZeroCallMruOuterLoopDepth;
      Context.MruInnerLoopHeaderBlock = Plan.HeaderBlock;
      if (Plan.IsDeferredSelfLoop) {
        ZeroCallMruDeferHotPass = false;
        SelfLoopDepth = ZeroCallMruOuterLoopDepth;
      }
      Require(!ZeroCallMruMissBreakEmitted || ZeroCallMruHasSnapshot,
              "Wasm64 H2-w341 MRU miss break emitted without LoadIdx snapshot");
      if (ZeroCallMruMissBreakEmitted && ZeroCallMruHasSnapshot) {
        auto EmitColdLoadBlockTail = [&](bool IsHeaderTail) {
          Context.CurrentGuestRIP = MruB0SnapGuestRIP;
          Context.PendingGuestRIP = MruB0SnapPendingRIP;
          Context.CurrentBlockCompletedInsns = MruB0SnapCompletedInsns;
          Context.CurrentBlockSeenMarker = MruB0SnapSeenMarker;
          Context.PendingCarryInvert = MruB0SnapPendingCarryInvert;
          Context.RegBaseLocals = MruB0SnapRegBaseLocals;
          Context.CurrentBlockGuestInsns = BlockGuestInsnCount[Plan.LoadBlock];
          Context.NextBlockIndex = Plan.LoadBlock + 1;
          Context.MruMissExtraDepth = 1u + ExtraOuterUnused + (Plan.IsSplit ? 1u : 0u);
          Context.MruInnerLoopLastBlock = IsHeaderTail ? Plan.LastBlock : 0u;
          Context.HasLastSnapshotLocation = false;
          Context.SawTerminator = false;
          Function.RestoreLocalReadAliases(MruB0SnapReadAliases);
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Context.ClearKnownGPRConstants();
          Context.FlushedF32XmmMask = 0;
          Context.CachedPageBaseRaw = 0;
          Context.CachedPageBaseValid = false;
          Context.VerifiedSpanValid = false;
          Context.VerifiedSpanBaseRaw = 0;
          Context.VerifiedSpanDeltaLocal = UINT32_MAX;
          Context.VerifiedSpan2Valid = false;
          Context.VerifiedSpan2BaseRaw = 0;
          Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
          const auto SavedCurOps = BlockOps;
          const auto SavedCurDeadFlagSkip = DeadFlagSkip;
          const auto SavedCurCoalescedNTCount = CoalescedNTCount;
          DeadFlagSkip =
            (Plan.LoadBlock == Plan.HeaderBlock) ? MruB0SavedDeadFlagSkip : MruB1SavedDeadFlagSkip;
          CoalescedNTCount = 0;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          const bool SwapSaved = (Plan.LastBlock > Plan.HeaderBlock && Plan.LoadBlock == Plan.HeaderBlock);
          if (SwapSaved) {
            BlockOps = MruB0SavedOps;
            std::swap(DeadFlagDowngrade, MruB0SavedDeadFlagDowngrade);
            std::swap(DeferredCondTail, MruB0SavedDeferredCondTail);
            std::swap(ColdLoadFlagReplays, MruB0SavedColdLoadFlagReplays);
            std::swap(ColdEdgeReplayMasks, MruB0SavedColdEdgeReplayMasks);
            std::swap(ElideExtLoad, MruB0SavedElideExtLoad);
            std::swap(FusedNZCVSelects, MruB0SavedFusedNZCVSelects);
            std::swap(LiveAfterGpr, MruB0SavedLiveAfterGpr);
            ActiveMruLoadBlockIndex = Plan.LoadBlock;
          }
          Context.MruMissSkipL0Check = false;
          for (size_t K = Plan.LoadIdx; K < BlockOps.size(); ++K) {
            // Z3-w261: When LoadBlock has strictly 1 load and 0 stores, K == Plan.LoadIdx
            // is the sole op that could branch to ZeroCallMruMissBreakDepth, so both L0
            // MRU slots are guaranteed to have just missed for this exact guest VA.
            Context.MruMissSkipL0Check = (K == Plan.LoadIdx && Plan.SingleMemOpInLoadBlock);
            const bool KeepGoing = EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
            Context.MruMissSkipL0Check = false;
            if (!KeepGoing) {
              break;
            }
          }
          if (SwapSaved) {
            BlockOps = SavedCurOps;
            std::swap(DeadFlagDowngrade, MruB0SavedDeadFlagDowngrade);
            std::swap(DeferredCondTail, MruB0SavedDeferredCondTail);
            std::swap(ColdLoadFlagReplays, MruB0SavedColdLoadFlagReplays);
            std::swap(ColdEdgeReplayMasks, MruB0SavedColdEdgeReplayMasks);
            std::swap(ElideExtLoad, MruB0SavedElideExtLoad);
            std::swap(FusedNZCVSelects, MruB0SavedFusedNZCVSelects);
            std::swap(LiveAfterGpr, MruB0SavedLiveAfterGpr);
            ActiveMruLoadBlockIndex = UINT32_MAX;
          }
          DeadFlagSkip = SavedCurDeadFlagSkip;
          CoalescedNTCount = SavedCurCoalescedNTCount;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          Function.ClearAllLocalReadAliases();
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Require(Context.SawTerminator, "Wasm64 H2-w295 cold miss load tail missing terminator");
        };
        if (Plan.LastBlock == Plan.HeaderBlock || Plan.LoadBlock == Plan.LastBlock) {
          EmitColdLoadBlockTail(false);
        } else {
          Require(Function.Block(), "Wasm64 H2-w295 could not open cold B1 fallthrough block");
          EmitColdLoadBlockTail(true);
          Function.End(); // $to_cold_b1
          // Emit cold second block (uses $outer_hdr and NextBlockIndex = LastBlock + 1).
          Context.CurrentGuestRIP = MruB1StartGuestRIP;
          Context.PendingGuestRIP = MruB1StartPendingRIP;
          Context.CurrentBlockCompletedInsns = MruB1StartCompletedInsns;
          Context.CurrentBlockSeenMarker = MruB1StartSeenMarker;
          Context.PendingCarryInvert = MruB1StartPendingCarryInvert;
          Context.RegBaseLocals.fill(UINT32_MAX);
          Context.CurrentBlockGuestInsns = BlockGuestInsnCount[Plan.LastBlock];
          Context.NextBlockIndex = Plan.LastBlock + 1;
          Context.MruMissExtraDepth = 1u + ExtraOuterUnused + (Plan.IsSplit ? 1u : 0u);
          Context.MruInnerLoopLastBlock = 0u;
          Context.HasLastSnapshotLocation = false;
          Context.SawTerminator = false;
          Function.ClearAllLocalReadAliases();
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Context.ClearKnownGPRConstants();
          if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
            if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
              Context.PendingGuestRIP = true;
            } else {
              Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
              Function.LocalSet(WasmActiveGuestRIPLocal);
            }
            if (NeedsLoopBudgetCheck[Plan.LastBlock] ||
                (ExactInsnBudgetMode && !CheckTF &&
                 (BlockGuestInsnCount[Plan.LastBlock] > 0 ||
                  (HoistCyclicHeaderBudget && IsBudgetHeader[Plan.LastBlock] && MaxPathFromHeader[Plan.LastBlock] > 0)) &&
                 !EntryCheckedInPrologue && !ElidedByAcyclicHoist)) {
              EmitBudgetCheckWithHoist(Context.CurrentGuestRIP);
            }
          } else if (!CheckTF) {
            const uint64_t InternalRestartRIP =
              BlockFirstMarkerRIP[Plan.LastBlock] != 0 ? BlockFirstMarkerRIP[Plan.LastBlock] : BlockOwnerRIP[Plan.LastBlock];
            if (InternalRestartRIP != 0 &&
                (NeedsLoopBudgetCheck[Plan.LastBlock] ||
                 (ExactInsnBudgetMode &&
                  (BlockGuestInsnCount[Plan.LastBlock] > 0 ||
                   (HoistCyclicHeaderBudget && IsBudgetHeader[Plan.LastBlock] && MaxPathFromHeader[Plan.LastBlock] > 0)) &&
                  !ElidedByAcyclicHoist))) {
              EmitBudgetCheckWithHoist(InternalRestartRIP);
            }
          }
          const auto SavedB1DeadFlagSkip = DeadFlagSkip;
          const auto SavedB1CoalescedNTCount = CoalescedNTCount;
          DeadFlagSkip = MruB1SavedDeadFlagSkip;
          CoalescedNTCount = 0;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          Context.FlushedF32XmmMask = 0;
          Context.CachedPageBaseRaw = 0;
          Context.CachedPageBaseValid = false;
          // H3-w301: Clear both VerifiedSpan slots on cold-miss B1 tail
          // (matching Plan.IsSplit ClearKnownGPRConstants() reset below).
          Context.VerifiedSpanValid = false;
          Context.VerifiedSpanBaseRaw = 0;
          Context.VerifiedSpanDeltaLocal = UINT32_MAX;
          Context.VerifiedSpan2Valid = false;
          Context.VerifiedSpan2BaseRaw = 0;
          Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
          for (size_t K = 0; K < BlockOps.size(); ++K) {
            if (!EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second)) {
              break;
            }
          }
          DeadFlagSkip = SavedB1DeadFlagSkip;
          CoalescedNTCount = SavedB1CoalescedNTCount;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          Function.ClearAllLocalReadAliases();
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Require(Context.SawTerminator, "Wasm64 H2-w295 cold miss B1 tail missing terminator");
        }
      } else {
        Function.Unreachable();
      }
      if (Plan.IsSplit) {
        Function.End(); // $miss_b1
        Require(!ZeroCallMruB1MissBreakEmitted || ZeroCallMruB1HasSnapshot,
                "Wasm64 H2-w341 split MRU B1 miss break emitted without B1LoadIdx snapshot");
        if (ZeroCallMruB1MissBreakEmitted && ZeroCallMruB1HasSnapshot) {
          Context.CurrentGuestRIP = MruB1SnapGuestRIP;
          Context.PendingGuestRIP = MruB1SnapPendingRIP;
          Context.CurrentBlockCompletedInsns = MruB1SnapCompletedInsns;
          Context.CurrentBlockSeenMarker = MruB1SnapSeenMarker;
          Context.PendingCarryInvert = MruB1SnapPendingCarryInvert;
          Context.RegBaseLocals = MruB1SnapRegBaseLocals;
          Context.CurrentBlockGuestInsns = BlockGuestInsnCount[Plan.LastBlock];
          Context.NextBlockIndex = Plan.LastBlock + 1;
          Context.MruMissExtraDepth = 1u + ExtraOuterUnused;
          Context.MruInnerLoopLastBlock = 0u;
          Context.HasLastSnapshotLocation = false;
          Context.SawTerminator = false;
          Function.RestoreLocalReadAliases(MruB1SnapReadAliases);
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Context.ClearKnownGPRConstants();
          const auto SavedSplitDeadFlagSkip = DeadFlagSkip;
          const auto SavedSplitCoalescedNTCount = CoalescedNTCount;
          DeadFlagSkip = MruB1SavedDeadFlagSkip;
          CoalescedNTCount = 0;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          Context.FlushedF32XmmMask = 0;
          Context.CachedPageBaseRaw = 0;
          Context.CachedPageBaseValid = false;
          Context.VerifiedSpanValid = false;
          Context.VerifiedSpanBaseRaw = 0;
          Context.VerifiedSpanDeltaLocal = UINT32_MAX;
          Context.VerifiedSpan2Valid = false;
          Context.VerifiedSpan2BaseRaw = 0;
          Context.VerifiedSpan2DeltaLocal = UINT32_MAX;
          for (size_t K = Plan.B1LoadIdx; K < BlockOps.size(); ++K) {
            if (!EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second)) {
              break;
            }
          }
          DeadFlagSkip = SavedSplitDeadFlagSkip;
          CoalescedNTCount = SavedSplitCoalescedNTCount;
          PendingMaskedLoadDstLocal.reset();
          Context.ActiveColdLoadFlagReplay.reset();
          Function.ClearAllLocalReadAliases();
          Function.ClearConsumeDeadLocal();
          Context.CurrentStoreValueDeadAfterOp = false;
          Require(Context.SawTerminator, "Wasm64 H2-w302 split cold miss B1 tail missing terminator");
        } else {
          Function.Unreachable();
        }
      }
      if (!Plan.IsDeferredSelfLoop) {
        Function.End(); // $outer_hdr
      } else if (!DeferredLoopClosed) {
        Function.End(); // $outer_hdr (if unreachable fallback)
        if (ZeroCallMruDeferExitDepth != 0) {
          Function.End(); // $after_miss
          ZeroCallMruDeferExitDepth = 0;
        }
        DeferredLoopClosed = true;
        // H2-w337 P0: Hot-pass exits (budget or !jcc) still branch to $after_miss even
        // when the cold miss tail is unreachable (e.g. WholeSpan or local slow-path
        // bypassed MruMissBreakDepth). Always emit the shared exit epilogue so deferred
        // flags are materialized, WasmDeferredRetKindLocal is cleared, and budget
        // exhaustion resumes via WasmExitReason::Continue instead of falling into RET.
        if (DeferredTail.has_value()) {
          Function.ClearAllLocalReadAliases();
          EmitDeferredSelfLoopExitEpilogue();
        }
      }
      if (ExtraOuterUnused != 0) {
        Function.End(); // close unused outer $B_{H+1} so BlockIndex==H+2 closes $B_{H+2}!
      }
      Context.MruMissExtraDepth = 0u;
      Context.MruInnerLoopLastBlock = 0u;
      Context.MruInnerLoopHeaderBlock = std::nullopt;
      Context.DispatchLoopDepth = DispatchLoopDepth;
      ActiveMruPlan.reset();
    }
    if ((SelfLoopBranch && !DeferredTail) || (DeferredTail && !DeferredLoopClosed)) {
      Function.End();
    }
    if (!UseBlockLabels) {
      Function.End();
    }
  }
  if (UseDispatchTable || SingleLoopHeaderMultiEntry) {
    Function.End();
  }
  const uint64_t ProfEpiT0 = PhaseProf ? PhaseProfileNowNs() : 0;

  // Every initial/branch index has been resolved from a real block node. If no
  // emitted block matches, the IR or dispatch state is invalid; trap instead
  // of falling through with an uninitialized exit reason.
  Function.Unreachable();
  Function.End();
  // Wasm validation does not infer that this loop cannot exit. Keep the
  // non-void block ABI well-typed if the loop structure itself falls through.
  Function.Unreachable();
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (SharedSmcColdExitDepth != 0) {
    // Shared cold-only Case-B dual-VA SMC redispatch epilogue (H1 W244/W259).
    // Stack carries either InsnLen in [1, 15] (SnapshotAccessPC holds CurrentGuestRIP)
    // or full NextRIP (>= 16, WasmActiveGuestRIPLocal already set). Falls directly
    // into SharedColdExit with SnapshotTranslationMiss.
    Function.End();
    if (!HasPotentialGuestStore) {
      // H3-w281c: Read-only regions (e.g. qsort_cmp_u32, strcmp, strlen) contain
      // zero guest stores and cannot trigger post-store Case-B dual-VA SMC
      // redispatch; recover only AccessPC when the cold arm passed InsnLen < 16.
      Function.I64Const(16);
      Function.I64LtU();
      Function.If();
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(SnapshotAccessPC), "shared snapshot RO load access PC");
        Function.LocalSet(WasmActiveGuestRIPLocal);
      Function.End();
    } else {
      Function.LocalTee(WasmScratchLocal0);
      Function.I64Const(16);
      Function.I64LtU();
      Function.If();
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(SnapshotAccessPC), "shared snapshot SMC load access PC");
        Function.LocalTee(WasmActiveGuestRIPLocal);
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Add();
        Function.LocalSet(WasmScratchLocal0);
      Function.End();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load8U(SnapshotFaultCode), "shared snapshot SMC si_code");
      Function.I32Const(SnapshotSmcSiCode);
      Function.I32Eq();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load16U(SnapshotFaultError), "shared snapshot SMC err_code");
      Function.I32Const(SnapshotSmcRedispatch);
      Function.I32Eq();
      Function.I32And();
      Function.IfUnlikely();
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(SnapshotCompleted), "shared snapshot SMC load completed");
        Function.I64Const(1);
        Function.I64Add();
        Require(Function.I64Store(SnapshotCompleted), "shared snapshot SMC store completed+1");
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalSet(WasmActiveGuestRIPLocal);
      Function.End();
    }
    Function.I64Const(static_cast<int64_t>(SnapshotTranslationMiss));
  }
#endif
  Function.End();
  if (HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, &FastMem);
  }
  if (HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  if (RegionDeferredExtRetFlagKinds != 0) {
    EmitRegionDeferredExtRetFlagsReplay(Function, RegionDeferredExtRetFlagKinds);
  }
#if defined(WAFEX_SNAPSHOT_COMPILER)
  auto EmitSharedSubAssignReplay = [&]() {
    if (!SharedSubAssignReplay.Active) {
      return;
    }
    Function.LocalGet(WasmDeferredRetKindLocal);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    EmitSubAssignFlagsReplay(
      Function, LocalForRegister(SharedSubAssignReplay.DstReg),
      SharedSubAssignReplay.Const, SharedSubAssignReplay.Width,
      SharedSubAssignReplay.HasPF, SharedSubAssignReplay.HasAF,
      SharedSubAssignReplay.PreserveCF, SharedSubAssignReplay.CarryInvert);
    Function.I64Const(0);
    Function.LocalSet(WasmDeferredRetKindLocal);
    Function.End();
  };
  EmitSharedSubAssignReplay();
#endif
  EmitMaterializeGuestRegisters(Function, DirtyRegisters);
  EmitPublishGuestRIP(Function);
  Function.Return();
  if (SharedInvalidateExitDepth != 0) {
    Function.End();
    Function.LocalSet(WasmScratchLocal1);
    if (HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, &FastMem);
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    if (RegionDeferredExtRetFlagKinds != 0) {
      EmitRegionDeferredExtRetFlagsReplay(Function, RegionDeferredExtRetFlagKinds);
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    EmitSharedSubAssignReplay();
#endif
    EmitMaterializeGuestRegisters(Function, DirtyRegisters);
    EmitPublishGuestRIP(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Function.Call(ImportTracker.Map(*SystemImports.InvalidateCode));
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  }
  if (SharedTailExitDepth != 0) {
    Function.End();
    // C3-w202: Hoisted State.rip store — BranchOps.cpp:2122 is the sole branch to
    // SharedTailExitDepth and always leaves TargetRIP in WasmScratchLocal1.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip), 3), "Wasm64 JIT could not encode the shared guest RIP store");
    const SharedConstMICTargets SharedConstTargets {
      &SharedDistinctConstRIPs,
      SharedHasDynamicExit,
    };
    const ScopedSharedConstMICTargets ScopeSharedConst(&SharedConstTargets);
    EmitTailExitSequence(Function, DirtyRegisters, &SystemImports, &ImportTracker, WritesCsIdx,
                         GuestAddressSize == IR::OpSize::i64Bit, SharedConstExitRIP,
                         GuestEntry, &SelfReturnCallRelocs, HasLocalBudget, HasDeferredSyscallR11, &FastMem, false,
                         &TailProbeRelocs, ActivePrivateGlobalMIC);
  }
  if (!ColdRetRelocs.empty()) {
    const uint32_t MemLoadImport = ImportTracker.Map(*SystemImports.MemoryLoad);
    (void)FastMem.Register(WasmFastMemKind::Load64, MemLoadImport);
    if (SystemImports.ResolveTailTarget.has_value() && SystemImports.TailBlockType.has_value()) {
      (void)ImportTracker.Map(*SystemImports.ResolveTailTarget);
    }
  }
  uint32_t TailResolveImport = 0;
  const bool NeedTailProbeHelper =
    (!TailProbeRelocs.empty() || (!ColdRetRelocs.empty() && SystemImports.TailBlockType.has_value())) &&
    SystemImports.ResolveTailTarget.has_value();
  if (NeedTailProbeHelper) {
    TailResolveImport = ImportTracker.Map(*SystemImports.ResolveTailTarget);
  }
  const uint32_t BlockFuncIdx = SystemImports.DirectFunctionBaseIndex.value_or(
    static_cast<uint32_t>(ImportTracker.UsedImports.size()));
  if (!SelfReturnCallRelocs.empty()) {
    const uint32_t SelfFuncIdx = BlockFuncIdx;
    for (size_t PatchOffset : SelfReturnCallRelocs) {
      Require(Function.PatchCall(PatchOffset, SelfFuncIdx),
              "Wasm64 could not patch self return_call at offset {}", PatchOffset);
    }
  }
  const uint64_t ProfHelpersT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  if (PhaseProf) {
    PhaseProf->IrEmitEpilogueNs += ProfHelpersT0 - ProfEpiT0;
  }
  fextl::vector<WasmCompiledInternalHelper> InternalHelpers;
  if (!FastMem.Specs.empty()) {
    const uint32_t BaseHelperIdx = BlockFuncIdx + 1u;
    for (const auto& Reloc : FastMem.Relocs) {
      Require(Function.PatchCall(Reloc.PatchOffset, BaseHelperIdx + Reloc.HelperSlot),
              "Wasm64 could not patch FastMem call at offset {}", Reloc.PatchOffset);
    }
    InternalHelpers.reserve(FastMem.Specs.size());
#if defined(WAFEX_SNAPSHOT_COMPILER)
    const bool SinkLocalFastMemLoc =
      memory_snapshot() && (FastMem.HoistTracker == nullptr || SelectiveLocalFastMemMask != 0u) &&
      !SystemImports.DirectFlatGuestMemory && HasHoistedPageCache &&
      GuestAddressSize == IR::OpSize::i64Bit;
#else
    constexpr bool SinkLocalFastMemLoc = false;
#endif
#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
    std::optional<uint32_t> SharedProbeAddr32Idx;
    std::optional<uint32_t> SharedProbeEntryIdx;
    bool AppendSharedProbeAddr32 = false;
    bool AppendSharedProbeEntry = false;
    if (GuestAddressSize != IR::OpSize::i32Bit) {
      uint32_t Addr32Users = 0;
      uint32_t EntryUsers = 0;
      for (const auto& Spec : FastMem.Specs) {
        const bool IsProbeSpan =
          Spec.Kind == WasmFastMemKind::ProbeReadSpan || Spec.Kind == WasmFastMemKind::ProbeWriteSpan;
        if (!WasmFastMemTracker::IsHoistableKind(Spec.Kind)) {
          continue;
        }
        if (SystemImports.UseMem32Table32 && !IsProbeSpan) {
          ++Addr32Users;
        } else {
          ++EntryUsers;
        }
      }
      if (Addr32Users >= 2u) {
        const int8_t Existing = FastMem.Slots[static_cast<size_t>(WasmFastMemKind::InlineTlbProbeAddr32)];
        if (Existing >= 0) {
          SharedProbeAddr32Idx = BaseHelperIdx + static_cast<uint32_t>(Existing);
        } else {
          SharedProbeAddr32Idx = BaseHelperIdx + static_cast<uint32_t>(FastMem.Specs.size());
          AppendSharedProbeAddr32 = true;
        }
      }
      if (EntryUsers >= 2u) {
        const int8_t Existing = FastMem.Slots[static_cast<size_t>(WasmFastMemKind::InlineTlbProbe)];
        if (Existing >= 0) {
          SharedProbeEntryIdx = BaseHelperIdx + static_cast<uint32_t>(Existing);
        } else {
          SharedProbeEntryIdx = BaseHelperIdx + static_cast<uint32_t>(FastMem.Specs.size()) + (AppendSharedProbeAddr32 ? 1u : 0u);
          AppendSharedProbeEntry = true;
        }
      }
    }
#endif
    for (const auto& Spec : FastMem.Specs) {
      const bool SinkSpec =
        SinkLocalFastMemLoc && WasmFastMemTracker::IsHoistableKind(Spec.Kind) &&
        Spec.Kind != WasmFastMemKind::ProbeReadSpan && Spec.Kind != WasmFastMemKind::ProbeWriteSpan;
#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
      if (GuestAddressSize != IR::OpSize::i32Bit && WasmFastMemTracker::IsHoistableKind(Spec.Kind)) {
        const bool IsProbeSpan =
          Spec.Kind == WasmFastMemKind::ProbeReadSpan || Spec.Kind == WasmFastMemKind::ProbeWriteSpan;
        const std::optional<uint32_t> ProbeIdx =
          (SystemImports.UseMem32Table32 && !IsProbeSpan) ? SharedProbeAddr32Idx : SharedProbeEntryIdx;
        if (ProbeIdx.has_value()) {
          InternalHelpers.push_back(BuildFastMemHelperWithSharedProbe(
            Spec.Kind, Spec.FallbackLocalImport, false, SystemImports.UseMem32Table32, SinkSpec, *ProbeIdx));
          continue;
        }
      }
#endif
      InternalHelpers.push_back(GetCachedFastMemHelper(
        Spec.Kind, Spec.FallbackLocalImport, GuestAddressSize == IR::OpSize::i32Bit, SystemImports.UseMem32Table32, SinkSpec));
    }
#ifdef WAFEX_ENABLE_FAST_MEM_TLB_DEDUP
    if (AppendSharedProbeAddr32) {
      InternalHelpers.push_back(GetCachedFastMemHelper(
        WasmFastMemKind::InlineTlbProbeAddr32, 0, false, true, false));
    }
    if (AppendSharedProbeEntry) {
      InternalHelpers.push_back(GetCachedFastMemHelper(
        WasmFastMemKind::InlineTlbProbe, 0, false, SystemImports.UseMem32Table32, false));
    }
#endif
  }
  if (NeedTailProbeHelper) {
    const uint32_t TailProbeFuncIdx = BlockFuncIdx + 1u + static_cast<uint32_t>(InternalHelpers.size());
    for (size_t PatchOffset : TailProbeRelocs) {
      Require(Function.PatchCall(PatchOffset, TailProbeFuncIdx),
              "Wasm64 could not patch TailProbeHelper call at offset {}", PatchOffset);
    }
    const uint32_t ResolveImport = TailResolveImport;
    InternalHelpers.push_back(GetCachedTailProbeHelper(
      ResolveImport, WritesCsIdx, GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx,
      SystemImports.UseMem32Table32));
  }
  if (!ColdRetRelocs.empty()) {
    const uint8_t Load64Slot = static_cast<uint8_t>(FastMem.Slots[static_cast<size_t>(WasmFastMemKind::Load64)]);
    std::optional<uint32_t> ColdTailProbeIdx;
    std::optional<uint32_t> ColdResolveImport;
    if (SystemImports.ResolveTailTarget.has_value() && SystemImports.TailBlockType.has_value()) {
      ColdResolveImport = ImportTracker.Map(*SystemImports.ResolveTailTarget);
      if (NeedTailProbeHelper) {
        // TailProbeHelper is appended immediately after FastMem + optional shared TLB helpers.
        ColdTailProbeIdx = BlockFuncIdx + 1u + static_cast<uint32_t>(InternalHelpers.size()) - 1u;
      }
    }
    const uint32_t ColdRetFuncIdx = BlockFuncIdx + 1u + static_cast<uint32_t>(InternalHelpers.size());
    for (size_t PatchOffset : ColdRetRelocs) {
      Require(Function.PatchCall(PatchOffset, ColdRetFuncIdx),
              "Wasm64 could not patch ColdRet return_call at offset {}", PatchOffset);
    }
    const uint32_t Load64FuncIdx = BlockFuncIdx + 1u + static_cast<uint32_t>(Load64Slot);
#if defined(WAFEX_SNAPSHOT_COMPILER)
    const bool SinkLoc =
      memory_snapshot() && FastMem.HoistTracker == nullptr &&
      !SystemImports.DirectFlatGuestMemory && HasHoistedPageCache &&
      GuestAddressSize == IR::OpSize::i64Bit;
    const bool SnapMode = memory_snapshot();
#else
    constexpr bool SinkLoc = false;
    constexpr bool SnapMode = false;
#endif
    InternalHelpers.push_back(GetCachedColdRetHelper(
      Load64FuncIdx, SinkLoc, SnapMode, ExactInsnBudgetMode,
      ColdTailProbeIdx, ColdResolveImport, SystemImports.TailBlockType,
      SystemImports.UseMem32Table32));
  }
  const uint64_t ProfFinishT0 = PhaseProf ? PhaseProfileNowNs() : 0;
  if (PhaseProf) {
    PhaseProf->IrEmitHelpersNs += ProfFinishT0 - ProfHelpersT0;
  }
  const auto BodyView = Function.Finish();
  fextl::vector<uint8_t> Body;
  Body.resize(BodyView.Size);
  if (BodyView.Size != 0u) {
    std::memcpy(Body.data(), BodyView.Data, BodyView.Size);
  }
  const auto BranchHintSpan = Function.GetBranchHints();
  fextl::vector<CodeEmitter::BranchHint> BranchHints;
  if (!BranchHintSpan.empty()) {
    BranchHints.assign(BranchHintSpan.begin(), BranchHintSpan.end());
  }
  if (PhaseProf) {
    const uint64_t ProfEnd = PhaseProfileNowNs();
    const uint64_t FnIrSetup = PhaseProf->IrSetupAndScanNs - ProfPrevIrSetup;
    const uint64_t FnIrBlkPre = PhaseProf->IrBlockPrePassNs - ProfPrevIrBlkPre;
    const uint64_t FnTotal = ProfEnd - ProfT0;
    PhaseProf->IrEmitFinishNs += ProfEnd - ProfFinishT0;
    PhaseProf->IrEmitLoopNs += FnTotal > (FnIrSetup + FnIrBlkPre) ? (FnTotal - FnIrSetup - FnIrBlkPre) : 0;
  }
  Require(!Body.empty(), "Wasm64 IR compilation produced an empty function body");
  return Wasm64IRCompileResult {
    .FunctionBody = std::move(Body),
    .GuestEntry = GuestEntry,
    .GuestEntries = std::move(GuestEntries),
    .UsedImports = std::move(ImportTracker.UsedImports),
    .InternalHelpers = std::move(InternalHelpers),
    .BranchHints = std::move(BranchHints),
    .ExtraCodePages = std::move(ExtraCodePages),
    .PrivateGlobalCount = PrivateGlobalMIC.Allocated,
  };
}

} // namespace FEXCore::CPU
