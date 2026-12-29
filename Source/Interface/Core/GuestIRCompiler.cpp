// SPDX-License-Identifier: MIT
#include "GuestIRCompiler.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#include "Interpreter/ColdIR2BExport.h"
// A non-null destination exists only for the separate CIR trial entry.
std::vector<uint8_t>* snapshot_cold_destination();
bool snapshot_cold_probe_active();
bool snapshot_cold_read_only();
void snapshot_mark_cold_declined(const char* RejectReason, const char* RejectOpName);
#endif
#include "Runtime/RuntimeImports.h"
#if defined(WAFEX_SOFTWARE_PROBE)
#include <FEXCore/Core/CoreState.h>
void BindSoftwareProbeThread(FEXCore::Core::InternalThreadState*);
#endif
#endif
#include <FEXCore/Core/GuestState.h>

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
#if !defined(WAFEX_SNAPSHOT_COMPILER) || defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#define WAFEX_HAS_PRERA_CIR3_E2E 1
#include "Interface/Core/ColdFrontendReuseCache.h"
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include "Interface/Core/Interpreter/ColdIRPreRAExport.h"
#else
#define WAFEX_HAS_PRERA_CIR3_E2E 0
#endif
#include "Interface/Core/CodeManager.h"
#include "Interface/Core/Runtime/PersistentBlockCache.h"
#include "Interface/Core/Frontends/GuestFrontend.h"
#include "Interface/Core/JIT/CompilePhaseProfile.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/PassManager.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>

#include "Interface/IR/WasmPasses.h"

#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <sys/mman.h>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(ARCHITECTURE_wasm64)
namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX
#endif

#if defined(WAFEX_GUEST_IR_PROVIDE_STUBS)
namespace FEXCore::CPU {
bool AccessWasmGuestIntegerStore(uint64_t, uint64_t, FEXCore::Core::CpuStateFrame*, uint32_t, bool) {
  return false;
}
} // namespace FEXCore::CPU
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
// H1-w303 (v1.9.38): Defined in SnapshotCompiler/main.cpp (zero header edits).
bool snapshot_branch_page_allowed();
bool snapshot_get_page2(uint64_t* out_base, size_t* out_size);
const uint8_t* snapshot_get_page2_ptr();
static thread_local bool g_inline_leaf_omit_epoch = false;
void snapshot_record_used_page2(uint64_t used_base, uint32_t min_off, uint32_t span_len);
bool snapshot_has_branch_page_request();
bool snapshot_try_request_branch_page(uint64_t target_pc);
unsigned snapshot_get_reads();
unsigned snapshot_get_markers();
void snapshot_begin_leaf_batch();
void snapshot_end_leaf_batch();
void snapshot_reset_batch_region(uint64_t entry_pc);
void snapshot_inc_h1_w306_skipped_double_compile();
void snapshot_record_h1_w306_attempt(uint32_t kind);
#endif

namespace Wafex::GuestIR {

namespace {
class DummySignalDelegator final : public FEXCore::SignalDelegator {};

class DummySyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  struct MappedRange {
    uint64_t Base {0};
    uint64_t Size {0};
  };
  std::vector<MappedRange> Ranges;

  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    for (const auto& R : Ranges) {
      if (Address >= R.Base && Address - R.Base < R.Size) {
        return {R.Base, R.Size, false};
      }
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (snapshot_branch_page_allowed()) {
      (void)snapshot_try_request_branch_page(Address);
    }
#endif
    return {0, 0, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

#if defined(WAFEX_SNAPSHOT_COMPILER)
// Locate a load/store pair in one guest instruction before reporting or
// lowering the block. FEX can discard a preceding flag producer if the
// arithmetic overwrites its flags. Regenerate the prefix to make it live.
uint32_t SnapshotLimit(const FEXCore::IR::IRListView& View, uint32_t Count, bool AllowAlignedFaultInMultiblock = false, bool DryRun = false, bool* OutSafeFirstInsnDowngrade = nullptr) {
  using namespace FEXCore::IR;
  if (OutSafeFirstInsnDowngrade) {
    *OutSafeFirstInsnDowngrade = false;
  }
  uint32_t Position = 0;
  auto ReturnLimit = [&](bool SafeSingleInsn) -> uint32_t {
    if (Position <= 1) {
      if (OutSafeFirstInsnDowngrade && Position == 1 && SafeSingleInsn) {
        *OutSafeFirstInsnDowngrade = true;
      }
      return 1;
    }
    return Position - 1;
  };
  bool HasLoad = false;
  RegClass LoadClass = RegClass::Invalid;
  OpSize LoadSize = OpSize::i8Bit;
  Ref LoadBlock = nullptr;
  bool PlainLoad = false;
  uint32_t StoreMemCount = 0;
  OpSize FirstStoreSize = OpSize::i8Bit;
  OpSize SecondStoreSize = OpSize::i8Bit;
  bool HasStoreMemPair = false;
  bool HasCheckAlignment = false;
  bool SawRmwInInsn = false;
  bool SawOtherMemInInsn = false;
  if (!DryRun) {
    set_isolated_split_store(false);
  }
  for (auto [Block, Header] : View.GetBlocks()) {
    (void)Header;
    for (auto [Node, Op] : View.GetCode(Block)) {
      switch (Op->Op) {
      case OP_GUESTOPCODE:
        ++Position;
        HasLoad = false;
        LoadClass = RegClass::Invalid;
        LoadSize = OpSize::i8Bit;
        LoadBlock = nullptr;
        PlainLoad = false;
        StoreMemCount = 0;
        FirstStoreSize = OpSize::i8Bit;
        SecondStoreSize = OpSize::i8Bit;
        HasStoreMemPair = false;
        HasCheckAlignment = false;
        SawRmwInInsn = false;
        SawOtherMemInInsn = false;
        break;
      case OP_PUSHTWO:
      case OP_POPTWO:
        // Post-RA pairing can move either access across an instruction
        // marker. Isolate to a single instruction boundary rather than
        // dropping the block when Count == 1.
        // Pairing depends on instruction 2, so instruction 1 alone does NOT
        // prove the downgrade for a full-budget query.
        if (Count > 1) return ReturnLimit(false);
        break;
      case OP_WASMLOADMEM:
        if (SawRmwInInsn && Count > 1) return ReturnLimit(true);
        PlainLoad = true;
        break;
      case OP_LOADMEM:
      case OP_LOADMEMPAIR:
        if (SawRmwInInsn && Count > 1) return ReturnLimit(true);
        SawOtherMemInInsn = true;
        break;
      case OP_WASMVLOADVECTORELEMENT:
        // FLDT splits an 80-bit load into WasmLoadMem (8B) + element load (2B).
        // Keep the instruction isolated so a faulting second page cannot commit
        // partial prefix state.
        if ((PlainLoad || SawRmwInInsn) && Count > 1) return ReturnLimit(true);
        break;
      case OP_LOADNAMEDVECTORCONSTANT: {
        // Synthesized inline via SystemImports.NamedVectorConstants so
        // standalone ExternalMM frames need no runtime constant-pool pointer.
        const auto Constant = View.GetOp<IROp_LoadNamedVectorConstant>(Node)->Constant;
        if (Constant != NamedVectorConstant::NAMED_VECTOR_ZERO &&
            static_cast<uint32_t>(Constant) >= static_cast<uint32_t>(NamedVectorConstant::NAMED_VECTOR_CONST_POOL_MAX))
          return 0;
        break;
      }
      case OP_STOREMEM:
        ++StoreMemCount;
        if (StoreMemCount == 1) FirstStoreSize = Op->Size;
        else if (StoreMemCount == 2) SecondStoreSize = Op->Size;
        // FSTPT splits an 80-bit store into two StoreMem ops (8B + 2B), and
        // MOVS pairs a load with a store. Isolate so prefix state stays exact
        // and the first store can pre-probe the full 10-byte write span.
        if ((PlainLoad || StoreMemCount > 1 || SawRmwInInsn) && Count > 1) return ReturnLimit(true);
        break;
      case OP_STOREMEMPAIR:
        if (SawRmwInInsn && Count > 1) return ReturnLimit(true);
        HasStoreMemPair = true;
        break;
      case OP_PUSH:
        // Indirect memory CALL reads its target before pushing the return
        // address. Neither fault may commit a new RSP.
        if ((HasLoad || SawRmwInInsn) && Count > 1) return ReturnLimit(true);
        SawOtherMemInInsn = true;
        break;
      case OP_MEMSET:
      case OP_MEMCPY:
        // C1-w144: Allow REP MOVS/STOS continuation inside multiblocks (ExternalMM
        // handles Count>=4 atomically per page via WafexMemoryBulkCopy/BulkSet with
        // exact partial RCX/RSI/RDI/DF progress via EmitRepMovsProgress/EmitRepStosProgress
        // and SnapshotCompleted/SnapshotRip via EmitBulkSnapshotLocation/EmitSnapshotFault).
        if (AllowAlignedFaultInMultiblock && Count > 1 && !SawRmwInInsn) break;
        if (Count > 1) return ReturnLimit(true);
        break;
      case OP_WASMCHECKALIGNMENT:
        HasCheckAlignment = true;
        if (AllowAlignedFaultInMultiblock && !SawRmwInInsn) break;
        [[fallthrough]];
      case OP_DIV:
      case OP_UDIV:
      case OP_BREAK:
      case OP_WASMX87WAIT:
      case OP_WASMCHECKX87PENDINGINVALID:
        // Synchronous faults do not retire the faulting instruction. Keep
        // preceding state live and committed even if the op would kill flags.
        if (Count > 1) return ReturnLimit(true);
        break;
      case OP_LOADMEMTSO:
        if (!DryRun) break;
        if ((HasLoad || SawRmwInInsn) && Count > 1) return ReturnLimit(true);
        {
          const auto* L = View.GetOp<IROp_LoadMemTSO>(Node);
          HasLoad = true;
          LoadClass = L->Class;
          LoadSize = L->Header.Size;
          LoadBlock = Block;
        }
        break;
      case OP_WASMLOADMEMTSO:
        if ((HasLoad || SawRmwInInsn) && Count > 1) return ReturnLimit(true);
        {
          const auto* L = View.GetOp<IROp_WasmLoadMemTSO>(Node);
          HasLoad = true;
          LoadClass = L->Class;
          LoadSize = L->Header.Size;
          LoadBlock = Block;
        }
        break;
      case OP_STOREMEMTSO: {
        if (SawRmwInInsn && Count > 1) return ReturnLimit(true);
        if (!HasLoad || !Position) break;
        const auto* Store = View.GetOp<IROp_StoreMemTSO>(Node);
        const bool IsScalarGprRmw =
          LoadClass == RegClass::GPR && Store->Class == RegClass::GPR &&
          LoadSize == Op->Size &&
          (Op->Size == OpSize::i8Bit || Op->Size == OpSize::i16Bit ||
           Op->Size == OpSize::i32Bit || Op->Size == OpSize::i64Bit);
        if (AllowAlignedFaultInMultiblock && Count > 1 && Position >= 1 && IsScalarGprRmw &&
            LoadBlock == Block && !PlainLoad && StoreMemCount == 0 &&
            !HasStoreMemPair && !HasCheckAlignment && !SawOtherMemInInsn) {
          // C1-w143: Lift H1-w296 Position==1 guard now that both
          // DeadFlagCalculationElimination (RedundantFlagCalculationElimination.cpp)
          // and NormalizeWasmDeadFlagALU (BranchFoldingPass.cpp) preserve all
          // prefix flags live across paired OP_WASMLOADMEMTSO + OP_STOREMEMTSO.
          // IRCompiler validates write permission on LoadMemTSO (WriteMru/ProbeWriteSpan
          // fast path, ReadForWrite cold fallback with err_code|=2) before any
          // register/flag mutation, and StoreMemTSO triggers SharedSmcColdExit on
          // any self-modifying code page.
          HasLoad = false;
          LoadClass = RegClass::Invalid;
          LoadSize = OpSize::i8Bit;
          LoadBlock = nullptr;
          SawRmwInInsn = true;
          break;
        }
        if (Count > 1) return ReturnLimit(true);
        if (!IsScalarGprRmw) return 0;
        if (!DryRun) {
          set_isolated_rmw(true);
        }
        break;
      }
      default: break;
      }
    }
  }
  // Only enable FSTPT split-store 64-bit base+8 preservation when the entire
  // isolated instruction is exactly an 8B + 2B StoreMem pair (never FXSAVE,
  // whose leading FCW/FSW/FTW/FOP 2B stores would read uninitialized
  // SnapshotRmwAddress + 8 == 0x8).
  if (!DryRun && Count == 1 && !PlainLoad && StoreMemCount == 2 &&
      FirstStoreSize == OpSize::i64Bit && SecondStoreSize == OpSize::i16Bit &&
      !HasStoreMemPair && !HasCheckAlignment) {
    set_isolated_split_store(true);
  }
  return Count;
}
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
// FEX can emit a trailing OP_GUESTOPCODE right before exiting on an
// unimplemented instruction (e.g. AVX-512 / xtest) without incrementing
// Generated.TotalInstructions. Prove that no guest semantic op follows it
// before suppressing the dangling exit marker.
bool IsDanglingExitMarker(const FEXCore::IR::IRListView& IR,
                          FEXCore::IR::Ref StartBlock,
                          FEXCore::IR::Ref MarkerNode) {
  using namespace FEXCore::IR;
  bool PassedMarker = false;
  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    if (!PassedMarker && BlockNode != StartBlock) continue;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      if (!PassedMarker) {
        if (CodeNode == MarkerNode) PassedMarker = true;
        continue;
      }
      switch (Op->Op) {
      case OP_INLINEENTRYPOINTOFFSET:
      case OP_ENTRYPOINTOFFSET:
      case OP_CARRYINVERT:
      case OP_STORECONTEXT:
      case OP_STORECONTEXTPAIR:
      case OP_INLINECONSTANT:
      case OP_CONSTANT:
      case OP_INVALIDATEFLAGS:
      case OP_EXITFUNCTION:
      case OP_ENDBLOCK:
        break;
      default:
        return false;
      }
    }
  }
  return PassedMarker;
}
#endif

void CollectIRTelemetry(const FEXCore::IR::IRListView& IR, IRPassTelemetry& Out, bool IsPost,
                        uint32_t ExpectedDecoded = 0, bool EmitSnapshotMarkers = false) {
  uint32_t SubNZCV = 0;
  uint32_t AddWithFlags = 0;
  uint32_t NZCVSelect = 0;
  uint32_t LoadContext = 0;
  uint32_t WasmBitSelect = 0;
  uint32_t WasmExtendALU = 0;
  uint32_t WasmMinMax = 0;
  uint32_t WasmAbs = 0;
  uint32_t WasmThreeWayCmp = 0;
  uint32_t WasmXorMul = 0;
  uint32_t WasmMaskALU = 0;
  uint32_t TotalOps = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  const bool PostDispatchSnapshot = IsPost && dispatch_snapshot();
  const bool EmitPostSnapshotMarkers = EmitSnapshotMarkers && PostDispatchSnapshot && memory_snapshot();
  const bool RecordPostSnapshotOperations = PostDispatchSnapshot && report_snapshot_operations();
  // Track only the flag writers admitted by the straight-line memory
  // profile. FEX normalizes carry at ordinary exits, after a possible miss.
  bool NormalizeCarry = false;
  uint32_t EmittedMarkers = 0;
#endif

  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      (void)CodeNode;
      ++TotalOps;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (EmitPostSnapshotMarkers) {
        switch (Op->Op) {
        case FEXCore::IR::OP_ANDWITHFLAGS:
        case FEXCore::IR::OP_TESTNZ:
        case FEXCore::IR::OP_ADDWITHFLAGS: NormalizeCarry = true; break;
        case FEXCore::IR::OP_SUBWITHFLAGS: NormalizeCarry = false; break;
        case FEXCore::IR::OP_CARRYINVERT: NormalizeCarry = !NormalizeCarry; break;
        case FEXCore::IR::OP_RMIFNZCV:
          if ((IR.GetOp<FEXCore::IR::IROp_RmifNZCV>(CodeNode)->Mask & 0x2u) != 0) {
            NormalizeCarry = false;
          }
          break;
        case FEXCore::IR::OP_GUESTOPCODE:
          if (ExpectedDecoded != 0 && EmittedMarkers == ExpectedDecoded &&
              IsDanglingExitMarker(IR, BlockNode, CodeNode)) {
            break;
          }
          record_snapshot_marker(IR.GetOp<FEXCore::IR::IROp_GuestOpcode>(CodeNode)->GuestEntryOffset, NormalizeCarry);
          ++EmittedMarkers;
          break;
        default: break;
        }
      }
      if (RecordPostSnapshotOperations) {
        const auto Name = FEXCore::IR::GetName(Op->Op);
        record_snapshot_op(Name.data(), Name.size());
      }
#endif
      switch (Op->Op) {
      case FEXCore::IR::IROps::OP_SUBNZCV: ++SubNZCV; break;
      case FEXCore::IR::IROps::OP_ADDWITHFLAGS: ++AddWithFlags; break;
      case FEXCore::IR::IROps::OP_NZCVSELECT: ++NZCVSelect; break;
      case FEXCore::IR::IROps::OP_LOADCONTEXT: ++LoadContext; break;
      case FEXCore::IR::IROps::OP_WASMBITSELECT: ++WasmBitSelect; break;
      case FEXCore::IR::IROps::OP_WASMEXTENDALU: ++WasmExtendALU; break;
      case FEXCore::IR::IROps::OP_WASMMINMAX: ++WasmMinMax; break;
      case FEXCore::IR::IROps::OP_WASMABS: ++WasmAbs; break;
      case FEXCore::IR::IROps::OP_WASMTHREEWAYCMP: ++WasmThreeWayCmp; break;
      case FEXCore::IR::IROps::OP_WASMXORMUL: ++WasmXorMul; break;
      case FEXCore::IR::IROps::OP_WASMMASKALU: ++WasmMaskALU; break;
      default: break;
      }
    }
  }

  if (!IsPost) {
    Out.PreBlockCount = IR.GetHeader()->BlockCount;
    Out.PreSubNZCVCount = SubNZCV;
    Out.PreAddWithFlagsCount = AddWithFlags;
    Out.PreNZCVSelectCount = NZCVSelect;
    Out.PreLoadContextCount = LoadContext;
    Out.PreTotalOps = TotalOps;
  } else {
    Out.PostBlockCount = IR.GetHeader()->BlockCount;
    Out.PostSubNZCVCount = SubNZCV;
    Out.PostAddWithFlagsCount = AddWithFlags;
    Out.PostNZCVSelectCount = NZCVSelect;
    Out.PostLoadContextCount = LoadContext;
    Out.PostTotalOps = TotalOps;
    Out.PostWasmBitSelectCount = WasmBitSelect;
    Out.PostWasmExtendALUCount = WasmExtendALU;
    Out.PostWasmMinMaxCount = WasmMinMax;
    Out.PostWasmAbsCount = WasmAbs;
    Out.PostWasmThreeWayCmpCount = WasmThreeWayCmp;
    Out.PostWasmXorMulCount = WasmXorMul;
    Out.PostWasmMaskALUCount = WasmMaskALU;
    Out.PostRA = IR.PostRA();
  }
}
} // namespace

struct GuestIRCompiler::Impl {
  struct HostMapping {
    uint64_t BasePC {0};
    size_t CodeSize {0};
    void* MapAddr {nullptr};
    size_t MapLen {0};
  };

  DummySignalDelegator SignalDelegator;
  DummySyscallHandler SyscallHandler;
  fextl::unique_ptr<FEXCore::Context::Context> Context;
  FEXCore::Context::ContextImpl* CtxImpl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};
  std::vector<HostMapping> HostMappings;
  std::unordered_map<uint64_t, size_t> HostMappingIndex;
  PreRAColdProbeFn PreRAProbe {nullptr};
  void* PreRAProbeUserData {nullptr};
#if WAFEX_HAS_PRERA_CIR3_E2E
  PreRACir3ModeOptions PreRACir3Mode {};
  bool HostStubSysImportsForTest {false};
  ColdFrontendReuseCache* ReuseCache {nullptr};
  ColdProbeFallbackReuseSession* ReuseSession {nullptr};
  uint64_t ReuseSessionId {1u};
  uint64_t ReuseCodePageEpoch {1u};
  uint64_t ReusePageAuthFlags {1u};
  bool ReuseExactFrontendCapture {false};
  bool ReuseDiffPCFrontendReuse {false};
  bool ReuseReadOnlyConsumer {false};
  bool ReuseInSpanInlinedCall {false};
#endif
  FEXCore::Core::CPUState::gdt_segment GDT[32] {};
  bool X86GdtInitialized {false};

  bool EnsureMappedX86Region(uint64_t BasePC, const uint8_t* Code, size_t CodeSize, std::string& OutError) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (!bind_snapshot(BasePC, Code, CodeSize)) {
      OutError = "Invalid x86 instruction snapshot";
      return false;
    }
    SyscallHandler.Ranges.clear();
    SyscallHandler.Ranges.push_back({BasePC, CodeSize});
    uint64_t Page2Base = 0;
    size_t Page2Size = 0;
    if (!g_inline_leaf_omit_epoch && snapshot_branch_page_allowed() && snapshot_get_page2(&Page2Base, &Page2Size)) {
      SyscallHandler.Ranges.push_back({Page2Base, Page2Size});
    }
    Thread->FrontendDecoder->ResetExecutableRangeCache();
    return true;
#else
    // Reuse the allocation, not the preceding region's instruction bytes.
    // HostMappings and the decoder's executable ranges are appended together.
    if (const auto It = HostMappingIndex.find(BasePC); It != HostMappingIndex.end()) {
      const size_t I = It->second;
      auto& M = HostMappings[I];
      const size_t Offset = static_cast<size_t>(BasePC & 4095ULL);
      if (Offset > M.MapLen || CodeSize > M.MapLen - Offset) {
        OutError = "Replacement x86 region exceeds its host mapping";
        return false;
      }
      auto* Dest = static_cast<uint8_t*>(M.MapAddr) + Offset;
      if (M.CodeSize != CodeSize || std::memcmp(Dest, Code, CodeSize) != 0) {
        std::memmove(Dest, Code, CodeSize);
        if (CodeSize < M.CodeSize) {
          std::memset(Dest + CodeSize, 0, M.CodeSize - CodeSize);
        }
        M.CodeSize = CodeSize;
        SyscallHandler.Ranges[I].Size = CodeSize;
        Thread->FrontendDecoder->ResetExecutableRangeCache();
      }
      return true;
    }
    if (CodeSize > UINT64_MAX - BasePC || BasePC + CodeSize > UINT64_MAX - 4095ULL) {
      OutError = "Invalid x86 region extent";
      return false;
    }
    const uint64_t PageBase = BasePC & ~4095ULL;
    const uint64_t PageEnd = (BasePC + CodeSize + 4095ULL) & ~4095ULL;
    const size_t MapLen = static_cast<size_t>(PageEnd - PageBase);
    void* Mapped = mmap(reinterpret_cast<void*>(PageBase), MapLen, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (Mapped == MAP_FAILED || reinterpret_cast<uintptr_t>(Mapped) != PageBase) {
      if (Mapped != MAP_FAILED) munmap(Mapped, MapLen);
      OutError = "mmap(MAP_FIXED_NOREPLACE) failed for x86_64 guest region";
      return false;
    }
    std::memcpy(reinterpret_cast<void*>(BasePC), Code, CodeSize);
    HostMappingIndex.emplace(BasePC, HostMappings.size());
    HostMappings.push_back({BasePC, CodeSize, Mapped, MapLen});
    SyscallHandler.Ranges.push_back({BasePC, CodeSize});
    return true;
#endif
  }

  void EnsureX86Gdt() {
    if (X86GdtInitialized || !Thread || !Thread->CurrentFrame) return;
    auto* Frame = Thread->CurrentFrame;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = GDT;
    Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* CodeSegment = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(CodeSegment, 0);
    FEXCore::Core::CPUState::SetGDTLimit(CodeSegment, 0xfffff);
    Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CodeSegment);
    CodeSegment->L = 1;
    CodeSegment->D = 0;
    X86GdtInitialized = true;
  }

  Impl() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
#if defined(WAFEX_SNAPSHOT_COMPILER)
    // The external scheduler currently charges one decoded basic block at a time.
    if (dispatch_snapshot()) FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
#else
    if (const char* SingleBlockEnv = std::getenv("WAFEX_HOST_SINGLEBLOCK");
        SingleBlockEnv && SingleBlockEnv[0] == '1' && SingleBlockEnv[1] == '\0') {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    }
#endif
    FEXCore::HostFeatures HostFeatures = FEX::FetchHostFeatures();
#if !defined(ARCHITECTURE_wasm64)
    FEX::ApplyWasmHostFeatures(HostFeatures);
#endif
    HostFeatures.SupportsCodeByteValidation = false;
    Context = FEXCore::Context::Context::CreateNewContext(HostFeatures);
    Context->SetSignalDelegator(&SignalDelegator);
    Context->SetSyscallHandler(&SyscallHandler);
    if (Context->InitCore()) {
      CtxImpl = static_cast<FEXCore::Context::ContextImpl*>(Context.get());
      Thread = Context->CreateThread();
#if defined(WAFEX_SOFTWARE_PROBE)
      BindSoftwareProbeThread(Thread);
#endif
#if !defined(ARCHITECTURE_wasm64)
      // On ARCHITECTURE_wasm64, CreateThread() constructs Wasm64JITCore (JIT.cpp:136),
      // which already calls ConfigureWasmPasses(*Thread->PassManager). Calling it again
      // here inserts a duplicate unnamed ContextAccessNormalization pass before "RA".
      if (Thread && Thread->PassManager) {
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);
      }
#endif
    }
  }

  ~Impl() {
    for (const auto& M : HostMappings) {
      if (M.MapAddr && M.MapAddr != MAP_FAILED) {
        munmap(M.MapAddr, M.MapLen);
      }
    }
    if (Context && Thread) {
      Context->DestroyThread(Thread);
      Thread = nullptr;
    }
    Context.reset();
    FEXCore::Config::Shutdown();
  }

  struct DirectCallSite {
    uint32_t Instructions {};
    uint32_t Bytes {};
    uint64_t Target {};
  };

#if defined(WAFEX_SNAPSHOT_COMPILER)
  // A trailing E8 byte alone is ambiguous: it can be part of a displacement
  // or immediate. Require a post-RA instruction boundary at exactly end - 5.
  void FindDirectCall(const GuestRegionSpec& Region, const FEXCore::IR::IRListView& View,
                      DirectCallSite& Site) {
    const auto& Blocks = Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
    if (Blocks.empty()) return;
    const auto& B = Blocks.front();
    if (B.Entry != Region.EntryPC || B.NumInstructions == 0 || B.NumInstructions >= 50 ||
        B.Size < 5 || B.Size > Region.CodeSize || B.Entry < Region.BasePC ||
        B.Entry - Region.BasePC > Region.CodeSize - B.Size) return;
    const auto Offset = B.Size - 5;
    const auto* Call = Region.Code + (B.Entry - Region.BasePC) + Offset;
    if (*Call != 0xe8) return;
    for (auto [Block, Header] : View.GetBlocks()) {
      (void)Header;
      for (auto [Node, Op] : View.GetCode(Block)) {
        if (Op->Op != FEXCore::IR::OP_GUESTOPCODE ||
            View.GetOp<FEXCore::IR::IROp_GuestOpcode>(Node)->GuestEntryOffset != Offset) continue;
        int32_t Disp {};
        std::memcpy(&Disp, Call + 1, sizeof(Disp));
        const auto Target = B.Entry + B.Size + static_cast<uint64_t>(static_cast<int64_t>(Disp));
        if (Target >= (1ULL << 47)) return;
        Site = {static_cast<uint32_t>(B.NumInstructions), static_cast<uint32_t>(B.Size), Target};
        return;
      }
    }
  }
#endif

  bool CompileSingleRegionIR(
      FEXCore::GuestArch Arch,
      const GuestRegionSpec& Region,
      const FEXCore::CPU::WasmSystemImports& Imports,
      uint32_t& OutDecodedInsns,
      IRPassTelemetry* OutTelemetry,
      FEXCore::CPU::Wasm64IRCompileResult& OutCompilation,
      std::string& OutError,
      bool EnableMultiblock = false,
      uint32_t* OutDecodedBytes = nullptr,
      bool Compat32 = false,
      [[maybe_unused]] DirectCallSite* CallSite = nullptr,
      std::vector<uint8_t>* OutPreRAPayload = nullptr
#if WAFEX_HAS_PRERA_CIR3_E2E
      , const ColdFrontendReuseKeyView* ReuseStoreKeyTemplate = nullptr
      , uint32_t SnapshotLimitDowngradedFrom = 0u
#endif
  ) {
    if (OutDecodedBytes) {
      *OutDecodedBytes = 0u;
    }
    if (!Region.Code || Region.CodeSize == 0) {
      OutError = "Empty guest code buffer";
      return false;
    }
    if (Arch == FEXCore::GuestArch::Unknown || Arch == FEXCore::GuestArch::X86_32) {
      OutError = "Unsupported guest architecture in GuestIRCompiler";
      return false;
    }

    if (Arch == FEXCore::GuestArch::X86_64) {
      auto* Prof = FEXCore::CPU::ActiveCompilePhaseProfile();
      const uint64_t ProfStart = Prof ? FEXCore::CPU::PhaseProfileNowNs() : 0;
      if (!EnsureMappedX86Region(Region.BasePC, Region.Code, Region.CodeSize, OutError)) {
        return false;
      }
      EnsureX86Gdt();
      struct MultiblockGuard {
        FEXCore::Context::ContextImpl* Ctx {nullptr};
        bool Prev {false};
        MultiblockGuard(FEXCore::Context::ContextImpl* C, bool Enable) : Ctx(C) {
#if defined(ARCHITECTURE_wasm64)
          if (Ctx && Enable) {
            Prev = Ctx->Config.Multiblock();
            Ctx->Config.Multiblock.Set(true);
          } else {
            Ctx = nullptr;
          }
#else
          (void)Enable;
          Ctx = nullptr;
#endif
        }
        ~MultiblockGuard() {
#if defined(ARCHITECTURE_wasm64)
          if (Ctx) {
            Ctx->Config.Multiblock.Set(Prev);
          }
#endif
        }
      } MBGuard(CtxImpl, EnableMultiblock);
      // FEX decodes from CS.L, then checks the decoded mode against the
      // context in BeginFunction. Keep both in sync, including prefix retries.
      struct DecodeModeGuard {
        FEXCore::Context::ContextImpl* Ctx;
        FEXCore::Core::CPUState::gdt_segment& Code;
        bool PreviousMode;
        FEXCore::Core::CPUState::gdt_segment PreviousCode;

        DecodeModeGuard(FEXCore::Context::ContextImpl* C, FEXCore::Core::CPUState::gdt_segment& Segment, bool Compat)
          : Ctx(C), Code(Segment), PreviousMode(C->Config.Is64BitMode()), PreviousCode(Segment) {
#if defined(ARCHITECTURE_wasm64)
          Ctx->Config.Is64BitMode.Set(!Compat);
          Code.L = !Compat;
          Code.D = Compat;
#else
          (void)Compat;
#endif
        }

        ~DecodeModeGuard() {
#if defined(ARCHITECTURE_wasm64)
          Code = PreviousCode;
          Ctx->Config.Is64BitMode.Set(PreviousMode);
#endif
        }
      } ModeGuard(CtxImpl, GDT[FEXCore::Core::CPUState::DEFAULT_USER_CS], Compat32);
      Thread->CurrentFrame->State.rip = Region.EntryPC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, Region.EntryPC, Region.MaxInstructions);
      if (Prof) {
        Prof->SetupNs += FEXCore::CPU::PhaseProfileNowNs() - ProfStart;
      }

      auto ComputeDecodedSpanBytes = [&](bool RecordPage2) -> uint32_t {
        uint32_t ProvenSpan = 0u;
        if (Thread->FrontendDecoder &&
            Region.CodeSize <= UINT64_MAX - Region.BasePC &&
            Region.EntryPC >= Region.BasePC) {
          const uint64_t RegionEnd = Region.BasePC + Region.CodeSize;
          uint64_t Page2Base = 0;
          size_t Page2Size = 0;
          const bool HasPage2 =
#if defined(WAFEX_SNAPSHOT_COMPILER)
              snapshot_branch_page_allowed() && snapshot_get_page2(&Page2Base, &Page2Size);
#else
              false;
#endif
          const uint64_t Page2End = HasPage2 ? (Page2Base + Page2Size) : 0;
          if (Region.EntryPC <= RegionEnd) {
            const auto& DecodedBlocks =
                Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
            if (!DecodedBlocks.empty()) {
              uint64_t MinStart = UINT64_MAX;
              uint64_t MaxEnd = Region.EntryPC;
              uint64_t P2MinStart = UINT64_MAX;
              uint64_t P2MaxEnd = 0;
              bool Sound = true;
              for (const auto& Block : DecodedBlocks) {
                if (Block.Size == 0u || Block.Size > UINT64_MAX - Block.Entry) {
                  Sound = false;
                  break;
                }
                const uint64_t End = Block.Entry + Block.Size;
                if (Block.Entry >= Region.EntryPC && End <= RegionEnd) {
                  if (Block.Entry < MinStart) MinStart = Block.Entry;
                  if (End > MaxEnd) MaxEnd = End;
                } else if (HasPage2 && Block.Entry >= Page2Base && End <= Page2End) {
                  if (Block.Entry < P2MinStart) P2MinStart = Block.Entry;
                  if (End > P2MaxEnd) P2MaxEnd = End;
                } else {
                  Sound = false;
                  break;
                }
              }
              if (Sound && MinStart >= Region.EntryPC && MaxEnd > Region.EntryPC) {
                const uint64_t Span = MaxEnd - Region.EntryPC;
                if (Span <= 0xffffu) {
                  ProvenSpan = static_cast<uint32_t>(Span);
                }
#if defined(WAFEX_SNAPSHOT_COMPILER)
                if (RecordPage2 && HasPage2 && P2MaxEnd > P2MinStart) {
                  snapshot_record_used_page2(
                      Page2Base,
                      static_cast<uint32_t>(P2MinStart - Page2Base),
                      static_cast<uint32_t>(P2MaxEnd - P2MinStart));
                }
#else
                (void)RecordPage2;
#endif
              }
            }
          }
        }
        return ProvenSpan;
      };

      struct PreRAProbeCtx {
        PreRAColdProbeFn Hook {nullptr};
        void* UserData {nullptr};
        FEXCore::Core::InternalThreadState* Thread {nullptr};
        const GuestRegionSpec* Region {nullptr};
        uint32_t (*ComputeSpan)(void*) {nullptr};
        void* SpanCtx {nullptr};
        bool Invoked {false};
        bool Accepted {false};
        uint32_t DecodedBytes {0};
        std::vector<uint8_t> PayloadBytes;
      };
      auto SpanThunk = +[](void* Ctx) -> uint32_t {
        return (*static_cast<decltype(ComputeDecodedSpanBytes)*>(Ctx))(false);
      };
      PreRAProbeCtx ProbeCtx {
        PreRAProbe, PreRAProbeUserData, Thread, &Region, SpanThunk, &ComputeDecodedSpanBytes
      };
      struct PreRAHookGuard {
        FEXCore::IR::PassManager* PM {nullptr};
        void Reset() {
          if (PM) {
            PM->SetPreRAHook(nullptr, nullptr);
            PM = nullptr;
          }
        }
        ~PreRAHookGuard() { Reset(); }
      } HookGuard {nullptr};
      if (PreRAProbe != nullptr && OutPreRAPayload != nullptr && Thread->PassManager) {
        auto Adapter = +[](FEXCore::IR::IREmitter* IREmit, void* UD) -> bool {
          auto* Ctx = static_cast<PreRAProbeCtx*>(UD);
          if (!Ctx || !Ctx->Hook || !IREmit || !Ctx->Thread || !Ctx->Region) {
            return false;
          }
#if defined(WAFEX_SNAPSHOT_COMPILER)
          if (snapshot_has_branch_page_request()) {
            return false;
          }
          {
            uint64_t Page2Base = 0;
            size_t Page2Size = 0;
            if (snapshot_branch_page_allowed() && snapshot_get_page2(&Page2Base, &Page2Size)) {
              return false;
            }
          }
#endif
          const FEXCore::IR::IRListView View = IREmit->ViewIR();
          if (View.PostRA()) {
            return false;
          }
          // Fail closed if decoder metadata is missing, any block hit NOEXEC_INST or
          // PARTIAL_DECODE_INST, or any decoded block crosses the entry 4 KiB page.
          if (!Ctx->Thread->FrontendDecoder) {
            return false;
          }
          const auto* BlockInfo = Ctx->Thread->FrontendDecoder->GetDecodedBlockInfo();
          if (!BlockInfo || BlockInfo->Blocks.empty()) {
            return false;
          }
          using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
          const uint64_t EntryPC = Ctx->Region->EntryPC;
          const uint64_t EntryPage = EntryPC & ~4095ULL;
          const uint64_t EntryPageEnd = EntryPage + 4096ULL;
          uint32_t BlockInsns = 0u;
          for (const auto& Block : BlockInfo->Blocks) {
            if (Block.BlockStatus == Status::NOEXEC_INST ||
                Block.BlockStatus == Status::PARTIAL_DECODE_INST) {
              return false;
            }
            if (Block.Size == 0u || Block.Size > UINT64_MAX - Block.Entry) {
              return false;
            }
            if ((Block.Entry & ~4095ULL) != EntryPage ||
                Block.Entry + Block.Size > EntryPageEnd) {
              return false;
            }
            BlockInsns += static_cast<uint32_t>(Block.NumInstructions);
          }
#if defined(WAFEX_SNAPSHOT_COMPILER)
          if (memory_snapshot() &&
              (BlockInsns == 0u || SnapshotLimit(View, BlockInsns, false, /*DryRun=*/true) != BlockInsns)) {
            return false;
          }
#endif
          (void)BlockInsns;
          const uint32_t ProvenSpan = Ctx->ComputeSpan ? Ctx->ComputeSpan(Ctx->SpanCtx) : 0u;
          if (ProvenSpan == 0u ||
              ProvenSpan > Ctx->Region->CodeSize ||
              EntryPC < Ctx->Region->BasePC ||
              EntryPC - Ctx->Region->BasePC > Ctx->Region->CodeSize - ProvenSpan ||
              (EntryPC & 4095ULL) + ProvenSpan > 4096ULL) {
            return false;
          }
          Ctx->DecodedBytes = ProvenSpan;
          Ctx->Invoked = true;
          auto Res = Ctx->Hook(View, EntryPC, ProvenSpan, Ctx->UserData);
          if (Res.Accepted && !Res.PayloadBytes.empty()) {
            Ctx->Accepted = true;
            Ctx->PayloadBytes = std::move(Res.PayloadBytes);
            return true;
          }
          return false;
        };
        Thread->PassManager->SetPreRAHook(Adapter, &ProbeCtx);
        HookGuard.PM = Thread->PassManager.get();
      }

      uint64_t ProfPreRAStamp = 0;
      if (Prof && PreRAProbe == nullptr && Thread->PassManager) {
        auto StampAdapter = +[](FEXCore::IR::IREmitter*, void* UD) -> bool {
          *static_cast<uint64_t*>(UD) = FEXCore::CPU::PhaseProfileNowNs();
          return false;
        };
        Thread->PassManager->SetPreRAHook(StampAdapter, &ProfPreRAStamp);
        HookGuard.PM = Thread->PassManager.get();
      }
      const uint64_t BeforeRARuns = Thread->PassManager ? Thread->PassManager->GetRARunCount() : 0u;
      const uint64_t ProfGenStart = Prof ? FEXCore::CPU::PhaseProfileNowNs() : 0;
      auto Generated = CtxImpl->GenerateIR(Thread, Region.EntryPC, false, Region.MaxInstructions);
      const uint64_t ProfGenEnd = Prof ? FEXCore::CPU::PhaseProfileNowNs() : 0;
      if (Prof) {
        if (ProfPreRAStamp >= ProfGenStart && ProfPreRAStamp <= ProfGenEnd) {
          Prof->BeforePreRAHookNs += ProfPreRAStamp - ProfGenStart;
          Prof->AfterPreRAHookNs += ProfGenEnd - ProfPreRAStamp;
        } else {
          Prof->BeforePreRAHookNs += ProfGenEnd - ProfGenStart;
        }
      }
      // The callback writes into this invocation's ProbeCtx. SnapshotLimit
      // can retry a shorter prefix without a Pre-RA destination on the same
      // pass manager. Do not let that retry short-circuit into the outer
      // context and leave the inner invocation without a payload.
      HookGuard.Reset();
      const uint64_t AfterRARuns = Thread->PassManager ? Thread->PassManager->GetRARunCount() : 0u;
      if (OutTelemetry) {
        OutTelemetry->FrontendDecodeCount += 1u;
        OutTelemetry->RARunCount += static_cast<uint32_t>(AfterRARuns - BeforeRARuns);
        OutTelemetry->ShortCircuitedBeforeRA = Generated.ShortCircuitedBeforeRA;
        OutTelemetry->PreRAHookInvoked = ProbeCtx.Invoked;
        OutTelemetry->PreRAHookAccepted = ProbeCtx.Accepted;
      }
#if defined(WAFEX_SNAPSHOT_COMPILER)
      // Defense in depth: never let a pre-RA short-circuit bypass branch-page
      // requests, NX checks, or trailing partial-instruction prefix splitting.
      if (snapshot_has_branch_page_request()) {
        return false;
      }
      if (dispatch_snapshot()) {
        using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
        const auto& Blocks = Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
        if (Blocks.size() == 1 && Blocks[0].Entry == Region.EntryPC &&
            (Blocks[0].BlockStatus == Status::NOEXEC_INST || Blocks[0].BlockStatus == Status::PARTIAL_DECODE_INST)) {
          if (Generated.ShortCircuitedBeforeRA) {
            OutError = "Pre-RA hook bypassed partial/noexec instruction guard";
            return false;
          }
          const auto Count = Blocks[0].NumInstructions;
          if (Count > 1 && Count <= Region.MaxInstructions) {
            auto Prefix = Region;
            Prefix.MaxInstructions = Count - 1;
            return CompileSingleRegionIR(Arch, Prefix, Imports, OutDecodedInsns, OutTelemetry, OutCompilation, OutError, EnableMultiblock, OutDecodedBytes, Compat32, CallSite, OutPreRAPayload);
          }
          if (Count == 1 && Region.CodeSize < 15 && Region.CodeSize == 4096 - (Region.EntryPC & 4095)) {
            request_snapshot_page();
            return false;
          }
        }
      }
#endif
      if (Generated.ShortCircuitedBeforeRA) {
        if (!ProbeCtx.Accepted || !Generated.IRView || Generated.IRView->PostRA()) {
          OutError = "Pre-RA hook short-circuited without a valid accepted payload";
          return false;
        }
        OutDecodedInsns = static_cast<uint32_t>(Generated.TotalInstructions);
        if (OutDecodedBytes) {
          *OutDecodedBytes = ProbeCtx.DecodedBytes;
        }
        if (OutPreRAPayload) {
          *OutPreRAPayload = std::move(ProbeCtx.PayloadBytes);
        }
        if (OutTelemetry) {
          CollectIRTelemetry(*Generated.IRView, *OutTelemetry, false, OutDecodedInsns, false);
          OutTelemetry->PostRA = false;
        }
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (memory_snapshot()) {
          set_snapshot_decoded_end(ProbeCtx.DecodedBytes);
          uint32_t EmittedMarkers = 0u;
          for (auto [BlockNode, BlockHeader] : Generated.IRView->GetBlocks()) {
            (void)BlockHeader;
            for (auto [CodeNode, Op] : Generated.IRView->GetCode(BlockNode)) {
              if (Op->Op == FEXCore::IR::OP_GUESTOPCODE) {
                if (OutDecodedInsns != 0u && EmittedMarkers == OutDecodedInsns &&
                    IsDanglingExitMarker(*Generated.IRView, BlockNode, CodeNode)) {
                  break;
                }
                record_snapshot_marker(
                    Generated.IRView->GetOp<FEXCore::IR::IROp_GuestOpcode>(CodeNode)->GuestEntryOffset,
                    false);
                ++EmittedMarkers;
              }
            }
          }
        }
#endif
        return true;
      }
      if (!Generated.IRView || !Generated.IRView->PostRA()) {
        OutError = "X86_64 GenerateIR did not produce postRA IR view";
        return false;
      }
      OutDecodedInsns = static_cast<uint32_t>(Generated.TotalInstructions);
      const uint64_t ProfPostStart = Prof ? FEXCore::CPU::PhaseProfileNowNs() : 0;
      const uint32_t ProvenSpan = ComputeDecodedSpanBytes(true);
      if (OutDecodedBytes) {
        *OutDecodedBytes = ProvenSpan;
      }
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (OutDecodedBytes) {
        set_snapshot_decoded_end(*OutDecodedBytes);
      }
      if (memory_snapshot()) {
        bool SafeFirstInsnDowngrade = false;
        const uint32_t Limit = SnapshotLimit(*Generated.IRView, OutDecodedInsns,
                                             EnableMultiblock && Arch == FEXCore::GuestArch::X86_64,
                                             /*DryRun=*/false, &SafeFirstInsnDowngrade);
        if (!Limit || OutDecodedInsns > Region.MaxInstructions) {
          OutError = "Unsupported snapshot operand or instruction boundary";
          return false;
        }
        if (Limit < OutDecodedInsns) {
          auto Prefix = Region;
          Prefix.MaxInstructions = Limit;
#if WAFEX_HAS_PRERA_CIR3_E2E
          // Only stamp SnapshotLimitDowngradedFrom when instruction 1 itself
          // triggered Limit == 1 (and not a 2-insn OP_PUSHTWO/OP_POPTWO pair).
          // Otherwise the trigger lies past the sliced GuestBytes prefix and
          // must not match unrelated full-budget functions sharing that prefix.
          const uint32_t DowngradedFrom =
              (SafeFirstInsnDowngrade && Limit == 1u &&
               SnapshotLimitDowngradedFrom == 0u &&
               ReuseStoreKeyTemplate != nullptr && !ReuseStoreKeyTemplate->TrapFlagOrSingleStep)
                  ? Region.MaxInstructions
                  : 0u;
          return CompileSingleRegionIR(Arch, Prefix, Imports, OutDecodedInsns, OutTelemetry, OutCompilation, OutError,
                                       EnableMultiblock, OutDecodedBytes, Compat32, CallSite, nullptr,
                                       ReuseStoreKeyTemplate, DowngradedFrom);
#else
          return CompileSingleRegionIR(Arch, Prefix, Imports, OutDecodedInsns, OutTelemetry, OutCompilation, OutError,
                                       EnableMultiblock, OutDecodedBytes, Compat32, CallSite);
#endif
        }
      }
#endif
      if (OutTelemetry) {
        CollectIRTelemetry(*Generated.IRView, *OutTelemetry, true, OutDecodedInsns,
                           Arch == FEXCore::GuestArch::X86_64);
      }
#if WAFEX_HAS_PRERA_CIR3_E2E
      // Producer: capture verified single-block Post-RA IRListView after a
      // Pre-RA cold-probe decline (and after CollectIRTelemetry has emitted
      // exact snapshot markers) so an immediate matching single-block JIT
      // fallback can compile without re-decoding or re-running RA.
      if (!ReuseReadOnlyConsumer &&
          (ReuseSession != nullptr || ReuseCache != nullptr) &&
          ReuseStoreKeyTemplate != nullptr &&
          ProbeCtx.Invoked && !ProbeCtx.Accepted && !EnableMultiblock &&
#if defined(WAFEX_SNAPSHOT_COMPILER)
          snapshot_cold_probe_active() &&
#endif
          ProvenSpan > 0u && ProvenSpan <= Region.CodeSize &&
          (Region.EntryPC & 4095ULL) + ProvenSpan <= 4096ULL) {
        ColdFrontendSnapshotMeta Meta {};
        Meta.DecodedInstructions = OutDecodedInsns;
        // Match StoreKey.DecodedBytes (Region.CodeSize); exact proven instruction
        // span is preserved verbatim in ExactExceptionBoundaryPC - EntryPC.
        Meta.DecodedBytes = static_cast<uint32_t>(Region.CodeSize);
        Meta.ExactExceptionBoundaryPC = Region.EntryPC + ProvenSpan;
        Meta.PageAuthFlags = ReusePageAuthFlags;
        Meta.HasTrailingPartialInsn = false;
        Meta.CodePageEpoch = ReuseCodePageEpoch;
        Meta.SessionId = ReuseSessionId;
#if defined(WAFEX_SNAPSHOT_COMPILER)
        Meta.VerifiedSnapshotReads = snapshot_get_reads();
        Meta.VerifiedMarkerCount = snapshot_get_markers();
        if (isolated_rmw()) Meta.SnapshotMarkerFlags |= kSnapshotMarkerIsolatedRmw;
        if (isolated_split_store()) Meta.SnapshotMarkerFlags |= kSnapshotMarkerIsolatedSplitStore;
#else
        Meta.VerifiedSnapshotReads = 1u;
        Meta.VerifiedMarkerCount = OutDecodedInsns;
#endif
        // Fast scalar pre-gate before ANY IR walk when StoreOnlyBudgetProofEligible
        // is enabled: ineligible non-32 / non-closed probes skip ClassifyClosedBlockForReuse
        // entirely and hit RecordDeclinedColdProbeView's 3-instruction reject path.
        const bool ScalarBudgetOk =
            Arch == FEXCore::GuestArch::X86_64 && !Compat32 &&
            ReuseStoreKeyTemplate->BudgetContextSafe &&
            Region.MaxInstructions == 32u &&
            ReuseStoreKeyTemplate->MaxInstructions == Region.MaxInstructions &&
            OutDecodedInsns > 0u && OutDecodedInsns < Region.MaxInstructions &&
            Region.EntryPC == Region.BasePC && Region.CodeSize > 0u &&
            Region.CodeSize <= 4096ULL - (Region.EntryPC & 4095ULL) &&
            Region.CodeSize <= UINT64_MAX - Region.EntryPC;
        bool IsClosed = false;
        const bool NeedFullClassify =
            ScalarBudgetOk || (ReuseSession == nullptr) || !ReuseSession->StoreOnlyBudgetProofEligible();
        if (NeedFullClassify) {
          const auto Class = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
              *Generated.IRView, Region.BasePC, Region.CodeSize, false);
          IsClosed = Class.MultiblockClosed;
          Meta.MultiblockClosed = IsClosed;
          // Record ProducerMaxInstructions=32 only when the decoder proved a
          // complete, closed, non-truncated single block strictly below 32 insns
          // with a terminal exit (Return or indirect dynamic jump).
          if (ScalarBudgetOk && IsClosed && Class.TerminalExitForBudgetProof) {
            const auto* BlockInfo = Thread->FrontendDecoder
                ? Thread->FrontendDecoder->GetDecodedBlockInfo() : nullptr;
            if (BlockInfo && BlockInfo->Is64BitMode &&
                BlockInfo->Blocks.size() == 1u && BlockInfo->CodePages.size() == 1u &&
                *BlockInfo->CodePages.begin() == (Region.EntryPC & ~4095ULL)) {
              const auto& Block = BlockInfo->Blocks[0];
              using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
              if (Block.BlockStatus == Status::SUCCESS && Block.Entry == Region.EntryPC &&
                  Block.Size == ProvenSpan && Block.NumInstructions == OutDecodedInsns) {
                Meta.ProducerMaxInstructions = Region.MaxInstructions;
              }
            }
          }
        }
        ColdFrontendReuseKeyView StoreView = *ReuseStoreKeyTemplate;
        StoreView.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
        StoreView.EnableMultiblock = false;
        StoreView.MultiblockClosed = IsClosed;
        StoreView.CodePageEpoch = ReuseCodePageEpoch;
        StoreView.PageAuthFlags = ReusePageAuthFlags;
        StoreView.SessionId = ReuseSessionId;
        if (ReuseSession != nullptr) {
          (void)ReuseSession->RecordDeclinedColdProbeView(StoreView, *Generated.IRView, Meta);
        } else {
          ColdFrontendReuseKey StoreKey {};
          StoreKey.GuestArch = StoreView.GuestArch;
          StoreKey.EntryPC = StoreView.EntryPC;
          StoreKey.BasePC = StoreView.BasePC;
          StoreKey.RegionCodeSize = StoreView.RegionCodeSize;
          StoreKey.DecodedBytes = StoreView.DecodedBytes;
          StoreKey.HasPage2 = StoreView.HasPage2;
          StoreKey.Page2Base = StoreView.Page2Base;
          StoreKey.Page2Size = StoreView.Page2Size;
          if (StoreView.GuestBytesPtr && StoreView.GuestBytesSize > 0u) {
            StoreKey.GuestBytes.assign(StoreView.GuestBytesPtr,
                                       StoreView.GuestBytesPtr + StoreView.GuestBytesSize);
          }
          StoreKey.MaxInstructions = StoreView.MaxInstructions;
          StoreKey.BudgetContextSafe = StoreView.BudgetContextSafe;
          StoreKey.BudgetMemoryPages = StoreView.BudgetMemoryPages;
          StoreKey.Compat32 = StoreView.Compat32;
          StoreKey.EnableMultiblock = StoreView.EnableMultiblock;
          StoreKey.MultiblockClosed = StoreView.MultiblockClosed;
          StoreKey.EnableTailChaining = StoreView.EnableTailChaining;
          StoreKey.HoistFastMemHelpers = StoreView.HoistFastMemHelpers;
          StoreKey.ElideStraightlineBudgetCheck = StoreView.ElideStraightlineBudgetCheck;
          StoreKey.InlineExternalTLB = StoreView.InlineExternalTLB;
          StoreKey.ReadOnlyMemory = StoreView.ReadOnlyMemory;
          StoreKey.TrapFlagOrSingleStep = StoreView.TrapFlagOrSingleStep;
          StoreKey.AddressMode = StoreView.AddressMode;
          StoreKey.DispatchMode = StoreView.DispatchMode;
          StoreKey.RegionKind = StoreView.RegionKind;
          StoreKey.CodePageEpoch = StoreView.CodePageEpoch;
          StoreKey.PageAuthFlags = StoreView.PageAuthFlags;
          StoreKey.SessionId = StoreView.SessionId;
          ColdFrontendArtifact Art {};
          if (CapturedIRListSnapshot::CaptureToArtifact(*Generated.IRView, Meta, Art)) {
            (void)ReuseCache->Store(StoreKey, Art);
          }
        }
      }
#endif
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
      // Export while the post-allocation IR is alive. On rejection the very
      // same IR continues to the Wasm emitter, without a second decode.
      if (auto* Dest = snapshot_cold_destination();
          Dest && OutDecodedBytes && *OutDecodedBytes && *OutDecodedBytes <= Region.CodeSize &&
          !Compat32 && !EnableMultiblock && Region.EntryPC == Region.BasePC &&
          *OutDecodedBytes <= 256 && Region.CodeSize <= 4096 - (Region.EntryPC & 4095)) {
        Wafex::ColdIR::ColdIR2BExportInput Input {};
        Input.EntryRIP = Region.EntryPC;
        Input.GuestCodeBytes = *OutDecodedBytes;
        Input.ExpectedGuestInsns = OutDecodedInsns;
        Input.SkipCyclic = true;
        Input.ReadOnlyMemory = snapshot_cold_read_only();
        // Match the JIT path below. The exporter embeds the constant values,
        // never a compiler-frame address, into the immutable CIR payload.
        if (memory_snapshot() && Thread && Thread->CurrentFrame) {
          Input.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
        }
        auto Cold = Wafex::ColdIR::ExportPostRAToCIR2B(*Generated.IRView, Input);
        if (Cold.Success && Cold.GuestInsns == OutDecodedInsns &&
            Cold.Cir3Bytes.size() >= Wafex::ColdIR::kCir3HeaderBytes &&
            !std::memcmp(Cold.Cir3Bytes.data(), Wafex::ColdIR::kCir3Magic, 4)) {
          *Dest = std::move(Cold.Cir3Bytes);
          return true;
        }
        if (snapshot_cold_probe_active()) {
          snapshot_mark_cold_declined(
              Cold.Success ? "cir_result_mismatch" : Cold.RejectReason.c_str(),
              Cold.Success ? "" : Cold.RejectOpName.c_str());
          return false;
        }
      }
      // Probe callers only need to learn whether this PostRA block is
      // exportable. Do not build a non-linked one-block Wasm module that they
      // must immediately discard. Ordinary cold trials still fall through to
      // the same IR and emit Wasm as before.
      if (snapshot_cold_probe_active()) {
        snapshot_mark_cold_declined("probe_precondition", "");
        return false;
      }
#endif
      auto BlockImports = Imports;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (memory_snapshot() && Thread && Thread->CurrentFrame) {
        BlockImports.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
      }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (CallSite && !Compat32 && EnableMultiblock && memory_snapshot() && snapshot_branch_page_allowed()) {
        FindDirectCall(Region, *Generated.IRView, *CallSite);
        if (CallSite->Instructions) {
          // An unstaged cross-page target needs Linux permission. Avoid
          // lowering a caller module that would be discarded on status 5.
          if (snapshot_try_request_branch_page(CallSite->Target)) return false;
        }
      }
#endif
#if WAFEX_HAS_PRERA_CIR3_E2E
      if (!ReuseReadOnlyConsumer &&
          (ReuseExactFrontendCapture || (ReuseDiffPCFrontendReuse && EnableMultiblock)) &&
          ReuseSession != nullptr &&
          ReuseStoreKeyTemplate != nullptr && !ProbeCtx.Invoked &&
#if defined(WAFEX_SNAPSHOT_COMPILER)
          snapshot_cold_destination() == nullptr && !snapshot_has_branch_page_request() &&
          snapshot_get_markers() == OutDecodedInsns &&
          (CallSite == nullptr || CallSite->Instructions == 0u || ReuseInSpanInlinedCall) &&
#endif
          ProvenSpan > 0u && ProvenSpan <= Region.CodeSize) {
        ColdFrontendReuseKeyView ExactView = *ReuseStoreKeyTemplate;
        ExactView.RegionKind = EnableMultiblock ? FrontendRegionKind::MultiBlockJIT
                                                : FrontendRegionKind::SingleBlockJIT;
        ExactView.EnableMultiblock = EnableMultiblock;
        ExactView.MaxInstructions = Region.MaxInstructions;
        ExactView.SnapshotLimitDowngradedFrom = SnapshotLimitDowngradedFrom;
        ExactView.CodePageEpoch = ReuseCodePageEpoch;
        ExactView.PageAuthFlags = ReusePageAuthFlags;
        ExactView.SessionId = ReuseSessionId;
        ExactView.MultiblockClosed =
            (!EnableMultiblock && !ExactView.HasPage2)
                ? CapturedIRListSnapshot::IsIRViewMultiblockClosed(
                      *Generated.IRView, Region.BasePC, Region.CodeSize, false)
                : false;
        const auto Spans = ComputeExactDecodedPageSpans(
            Thread->FrontendDecoder.get(), Region.BasePC, Region.CodeSize,
            ExactView.HasPage2, ExactView.Page2Base, ExactView.Page2Size, false);
        if (Spans.Sound) {
          ExactView.ProvenPage1Offset = Spans.Page1Offset;
          ExactView.ProvenPage1SpanBytes = Spans.Page1SpanBytes;
          if (Spans.HasPage2) {
            ExactView.ProvenPage2Offset = Spans.Page2Offset;
            ExactView.ProvenPage2SpanBytes = Spans.Page2SpanBytes;
          }
        }
        ColdFrontendSnapshotMeta ExactMeta {};
        ExactMeta.DecodedInstructions = OutDecodedInsns;
        ExactMeta.DecodedBytes = static_cast<uint32_t>(Region.CodeSize);
        ExactMeta.ExactExceptionBoundaryPC = Region.EntryPC + ProvenSpan;
        ExactMeta.PageAuthFlags = ReusePageAuthFlags;
        ExactMeta.HasTrailingPartialInsn = false;
        ExactMeta.CodePageEpoch = ReuseCodePageEpoch;
        ExactMeta.SessionId = ReuseSessionId;
        ExactMeta.MultiblockClosed = ExactView.MultiblockClosed;
        if (CallSite != nullptr) {
          ExactMeta.CallSiteInsns = CallSite->Instructions;
          ExactMeta.CallSiteBytes = CallSite->Bytes;
          ExactMeta.CallSiteTarget = CallSite->Target;
        }
#if defined(WAFEX_SNAPSHOT_COMPILER)
        ExactMeta.VerifiedSnapshotReads = snapshot_get_reads();
        ExactMeta.VerifiedMarkerCount = snapshot_get_markers();
        if (isolated_rmw()) ExactMeta.SnapshotMarkerFlags |= kSnapshotMarkerIsolatedRmw;
        if (isolated_split_store()) ExactMeta.SnapshotMarkerFlags |= kSnapshotMarkerIsolatedSplitStore;
#else
        ExactMeta.VerifiedSnapshotReads = 1u;
        ExactMeta.VerifiedMarkerCount = OutDecodedInsns;
#endif
        (void)ReuseSession->RecordExactFrontendView(ExactView, *Generated.IRView, ExactMeta);
      }
#endif
      if (Prof) {
        Prof->PostIRChecksNs += FEXCore::CPU::PhaseProfileNowNs() - ProfPostStart;
      }
      OutCompilation = FEXCore::CPU::CompileWasm64IR(
          *Generated.IRView, Region.EntryPC, false, std::nullopt, BlockImports, FEXCore::IR::OpSize::i64Bit);
      return true;
    }

    FEXCore::IR::OpDispatchBuilder Emitter {CtxImpl, Thread};
    Emitter.ResetWorkingList();

    OutDecodedInsns = 0;
    FEXCore::Frontend::Arm64SpeculativeCalleeHook Arm64SpecHook {};
    const FEXCore::Frontend::Arm64SpeculativeCalleeHook* Arm64SpecHookPtr = nullptr;
    struct Arm64SpecHookCtx {
      const uint8_t* Code {nullptr};
      size_t CodeSize {0};
      uint64_t BasePC {0};
      uint64_t SpecLeafTarget {0};
      const std::vector<std::pair<uint32_t, uint64_t>>* LiveSpecGPRs {nullptr};
    } SpecCtx {Region.Code, Region.CodeSize, Region.BasePC, 0, &Region.LiveSpecGPRs};

    if (Arch == FEXCore::GuestArch::Arm64) {
      auto ReadU32 = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 3ULL) != 0 ||
            Cand < Region.BasePC || Cand + 4 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        for (uint32_t I = 0; I < 16; ++I) {
          uint32_t Insn = 0;
          if (!ReadU32(Cand + static_cast<uint64_t>(I) * 4ULL, Insn)) break;
          if (Insn == 0xD65F03C0u) { // RET x30
            IsPureLeaf = HasBody;
            break;
          }
          // Reject branches/calls/svc and X30-clobbering insns inside pure leaf candidate
          const bool IsBranchOrSys =
              (Insn & 0xFC000000u) == 0x94000000u || (Insn & 0xFC000000u) == 0x14000000u ||
              (Insn & 0xFF000010u) == 0x54000000u || (Insn & 0x7E000000u) == 0x34000000u ||
              (Insn & 0x7E000000u) == 0x36000000u || (Insn & 0xFFFFFC1Fu) == 0xD61F0000u ||
              (Insn & 0xFFFFFC1Fu) == 0xD63F0000u || (Insn & 0xFFFFFC1Fu) == 0xD65F0000u ||
              (Insn & 0xFFE0001Fu) == 0xD4000001u;
          const bool ClobbersX30 =
              (Insn & 31u) == 30u ||
              (((Insn >> 27) & 7u) == 5u && ((Insn >> 22) & 1u) == 1u && ((Insn >> 10) & 31u) == 30u);
          if (IsBranchOrSys || ClobbersX30) {
            break;
          }
          HasBody = true;
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx >= 30) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    } else if (Arch == FEXCore::GuestArch::RiscV64 || Arch == FEXCore::GuestArch::RiscV32) {
      auto ReadU16RV = [&](uint64_t Addr, uint16_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 2 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 2);
        return true;
      };
      auto ReadU32RV = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 1ULL) != 0 ||
            Cand < Region.BasePC || Cand + 2 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        uint64_t ScanPC = Cand;
        for (uint32_t I = 0; I < 16; ++I) {
          uint16_t Low = 0;
          if (!ReadU16RV(ScanPC, Low)) break;
          if ((Low & 3u) != 3u) {
            const uint32_t Q = Low & 3u;
            const uint32_t Funct3 = (Low >> 13) & 7u;
            if (Q == 2u && Funct3 == 4u && ((Low >> 2) & 0x1Fu) == 0u) {
              IsPureLeaf = HasBody && (Low == 0x8082u);
              break;
            }
            if ((Q == 1u && (Funct3 == 1u || Funct3 == 5u || Funct3 == 6u || Funct3 == 7u)) ||
                ((Q == 1u || Q == 2u) && ((Low >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 2;
          } else {
            uint32_t W = 0;
            if (!ReadU32RV(ScanPC, W)) break;
            const uint32_t Op = W & 0x7Fu;
            if (Op == 0x67u || Op == 0x73u) {
              IsPureLeaf = HasBody && (W == 0x00008067u);
              break;
            }
            if (Op == 0x6Fu || Op == 0x63u ||
                (Op != 0x23u && Op != 0x27u && Op != 0x0Fu && ((W >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 4;
          }
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx == 0 || RegIdx >= 32) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    }

    if (!FEXCore::Frontend::DecodeGuestRegion(
            Arch, Emitter, Region.Code, Region.CodeSize, Region.BasePC, Region.EntryPC,
            Region.MaxInstructions, Region.IsThumb, OutDecodedInsns, Arm64SpecHookPtr)) {
      OutError = "Frontend IR emission failed";
      return false;
    }

    if (OutTelemetry) {
      CollectIRTelemetry(Emitter.ViewIR(), *OutTelemetry, false);
    }

    // Run FEXCore PassManager (ConfigureWasmPasses + RA) with non-x86 pruning.
    Thread->PassManager->Run(&Emitter, /*IsX86Guest=*/false);

    const FEXCore::IR::IRListView PostIR = Emitter.ViewIR();
    if (OutTelemetry) {
      CollectIRTelemetry(PostIR, *OutTelemetry, true);
    }
    if (!PostIR.PostRA()) {
      OutError = "PassManager did not produce PostRA IR";
      return false;
    }

    const FEXCore::IR::OpSize AddrSize =
        (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64)
            ? FEXCore::IR::OpSize::i64Bit
            : FEXCore::IR::OpSize::i32Bit;

    OutCompilation = FEXCore::CPU::CompileWasm64IR(
        PostIR, Region.EntryPC, false, std::nullopt, Imports, AddrSize);
    return true;
  }
};

GuestIRCompiler::GuestIRCompiler() : Impl_(std::make_unique<Impl>()) {}
GuestIRCompiler::~GuestIRCompiler() = default;

void GuestIRCompiler::SetPreRAColdProbe(PreRAColdProbeFn Hook, void* UserData) noexcept {
  if (!Impl_) {
    return;
  }
  Impl_->PreRAProbe = Hook;
  Impl_->PreRAProbeUserData = Hook ? UserData : nullptr;
}

void GuestIRCompiler::SetPreRACir3Mode(const PreRACir3ModeOptions& Options) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E
  if (!Impl_) {
    return;
  }
  Impl_->PreRACir3Mode = Options;
#else
  (void)Options;
#endif
}

void GuestIRCompiler::SetHostStubSysImportsForTest(bool Enable) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E && !defined(WAFEX_SNAPSHOT_COMPILER)
  if (!Impl_) {
    return;
  }
  Impl_->HostStubSysImportsForTest = Enable;
#else
  (void)Enable;
#endif
}

void GuestIRCompiler::SetColdFrontendReuseCache(ColdFrontendReuseCache* Cache,
                                                uint64_t SessionId,
                                                uint64_t CodePageEpoch,
                                                uint64_t PageAuthFlags) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E
  if (!Impl_) {
    return;
  }
  Impl_->ReuseCache = Cache;
  Impl_->ReuseSessionId = SessionId;
  Impl_->ReuseCodePageEpoch = CodePageEpoch;
  Impl_->ReusePageAuthFlags = PageAuthFlags;
#else
  (void)Cache;
  (void)SessionId;
  (void)CodePageEpoch;
  (void)PageAuthFlags;
#endif
}

void GuestIRCompiler::SetColdFrontendReuseSession(ColdProbeFallbackReuseSession* Session,
                                                  uint64_t SessionId,
                                                  uint64_t CodePageEpoch,
                                                  uint64_t PageAuthFlags,
                                                  bool EnableExactFrontendCapture,
                                                  bool EnableDiffPCFrontendReuse) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E
  if (!Impl_) {
    return;
  }
  Impl_->ReuseSession = Session;
  Impl_->ReuseSessionId = SessionId;
  Impl_->ReuseCodePageEpoch = CodePageEpoch;
  Impl_->ReusePageAuthFlags = PageAuthFlags;
  Impl_->ReuseExactFrontendCapture = (Session != nullptr) && EnableExactFrontendCapture;
  Impl_->ReuseDiffPCFrontendReuse = (Session != nullptr) && EnableDiffPCFrontendReuse;
#else
  (void)Session;
  (void)SessionId;
  (void)CodePageEpoch;
  (void)PageAuthFlags;
  (void)EnableExactFrontendCapture;
  (void)EnableDiffPCFrontendReuse;
#endif
}

void GuestIRCompiler::SetColdFrontendReuseReadOnlyConsumer(bool ReadOnly) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E
  if (!Impl_) {
    return;
  }
  Impl_->ReuseReadOnlyConsumer = ReadOnly;
#else
  (void)ReadOnly;
#endif
}

void GuestIRCompiler::SetColdFrontendReuseInSpanInlinedCall(bool Enable) noexcept {
#if WAFEX_HAS_PRERA_CIR3_E2E
  if (!Impl_) {
    return;
  }
  Impl_->ReuseInSpanInlinedCall = Enable;
#else
  (void)Enable;
#endif
}

namespace {

struct BatchCaptureState {
  std::vector<uint8_t> ModuleBytes;
  uint64_t NextSlot {1};
  size_t ExpectedCount {0};

  static bool Commit(void* UserData, uint32_t, const uint8_t* ModuleBytes, size_t Size,
                     uint64_t* TableSlots, size_t FunctionCount) {
    auto* Self = static_cast<BatchCaptureState*>(UserData);
    if (!Self || !ModuleBytes || Size == 0 || FunctionCount != Self->ExpectedCount) {
      return false;
    }
    Self->ModuleBytes.assign(ModuleBytes, ModuleBytes + Size);
    for (size_t i = 0; i < FunctionCount; ++i) {
      TableSlots[i] = Self->NextSlot++;
    }
    return true;
  }
};
} // namespace

GuestIRCompileResult GuestIRCompiler::CompileRegion(
    FEXCore::GuestArch Arch,
    const uint8_t* Code,
    size_t CodeSize,
    uint64_t BasePC,
    uint64_t EntryPC,
    uint32_t MaxInstructions,
    bool IsThumb,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    std::span<const std::pair<uint32_t, uint64_t>> LiveSpecGPRs,
    WasmAddressMode AddressMode,
    bool HoistFastMemHelpers,
    bool ElideStraightlineBudgetCheck,
    bool EnableMultiblock,
    bool InlineExternalTLB,
    bool Compat32) {
  GuestIRCompileResult Result;
  Result.Arch = Arch;
  Result.EntryPC = EntryPC;

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  struct CompileRegionProfGuard {
    FEXCore::CPU::CompilePhaseProfile* Prof;
    uint64_t T0;
    ~CompileRegionProfGuard() {
      if (Prof) {
        Prof->CompileRegionNs += FEXCore::CPU::PhaseProfileNowNs() - T0;
      }
    }
  };
  FEXCore::CPU::CompilePhaseProfile* const RegionProf = FEXCore::CPU::ActiveCompilePhaseProfile();
  const CompileRegionProfGuard RegionProfGuard {
      RegionProf, RegionProf ? FEXCore::CPU::PhaseProfileNowNs() : 0};

  static const bool UseRelaxedFma = []() {
    const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
    return !(DisableFma && DisableFma[0] == '1');
  }();

  // Optional cross-execve persistent block cache (enabled via WAFEX_PERSISTENT_BLOCK_CACHE_DIR).
  // Key covers every input determining the emitted self-contained Wasm64 bytes.
  auto& BlockCache = FEXCore::CPU::PersistentBlockCache::Default();
  const bool CacheActive = BlockCache.Enabled() && Code != nullptr && CodeSize > 0 && Impl_->PreRAProbe == nullptr;
  uint64_t CacheKeyHi = 0;
  uint64_t CacheKeyLo = 0;
  if (CacheActive) {
    auto MixU64 = [](uint64_t H, uint64_t V) noexcept {
      for (int I = 0; I < 8; ++I) {
        H ^= (V >> (I * 8)) & 0xFFULL;
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr auto HashCString = [](const char* S, uint64_t Seed) noexcept -> uint64_t {
      uint64_t H = Seed;
      for (; *S != '\0'; ++S) {
        H ^= static_cast<uint8_t>(*S);
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr uint64_t WafexCodegenAbiVersion = 1ULL;
    constexpr uint64_t WafexCodegenFingerprint =
        HashCString(__TIME__, HashCString(__DATE__, 0xCBF29CE484222325ULL ^ WafexCodegenAbiVersion));
    const uint64_t CodeSpanHashHi = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0xCBF29CE484222325ULL);
    const uint64_t CodeSpanHashLo = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0x84222325CBF29CE4ULL);
    const bool UseMem32ForKey = (AddressMode == WasmAddressMode::Mem32Table32);
    const uint64_t OptionFlags =
        (IsThumb ? 1ULL : 0ULL) |
        (EnableTailChaining ? 2ULL : 0ULL) |
        (UseRelaxedFma ? 4ULL : 0ULL) |
        (1ULL << 3) | // DirectFlatGuestMemory | NativeFloatMath fingerprint
        (UseMem32ForKey ? (1ULL << 4) : 0ULL) |
        (HoistFastMemHelpers ? (1ULL << 5) : 0ULL) |
        (ElideStraightlineBudgetCheck ? (1ULL << 6) : 0ULL) |
        (InlineExternalTLB ? (1ULL << 7) : 0ULL) |
        (Compat32 ? (1ULL << 8) : 0ULL);
    CacheKeyHi = MixU64(MixU64(MixU64(MixU64(CodeSpanHashHi, WafexCodegenFingerprint), BasePC), EntryPC),
                        static_cast<uint64_t>(CodeSize));
    CacheKeyLo = MixU64(MixU64(MixU64(MixU64(CodeSpanHashLo, WafexCodegenAbiVersion), MemoryPages), MaxInstructions ^ (EnableMultiblock ? 0x1000u : 0u)),
                        OptionFlags);
    // Mix speculative LiveSpecGPRs (sorted deterministically) and any AllowedIndirectTargets.
    // CompileRegion does not populate AllowedIndirectTargets today, but hashing Spec keeps the
    // key sound if callers extend CompileRegion later.
    if (!LiveSpecGPRs.empty()) {
      std::vector<std::pair<uint32_t, uint64_t>> SortedSpec(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
      std::sort(SortedSpec.begin(), SortedSpec.end());
      CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(SortedSpec.size()));
      for (const auto& [Reg, Val] : SortedSpec) {
        CacheKeyHi = MixU64(CacheKeyHi, Reg);
        CacheKeyLo = MixU64(CacheKeyLo, Val);
      }
    }
    const uint64_t SpecLeafCount = 0; // CompileRegion never sets SpecCtx.SpecLeafTarget outside AllowedIndirectTargets
    CacheKeyLo = MixU64(CacheKeyLo, SpecLeafCount);
    if (BlockCache.Lookup(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes)) {
      Result.Success = true;
      return Result;
    }
  }

  const bool UseMem32 = (AddressMode == WasmAddressMode::Mem32Table32);
  CodeEmitter::ModuleConfig Cfg {
      UseMem32 ? CodeEmitter::TableIndexWidth::I32 : CodeEmitter::TableIndexWidth::I64,
      UseMem32 ? CodeEmitter::MemoryAddressWidth::I32 : CodeEmitter::MemoryAddressWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  uint64_t MinimumPages = MemoryPages;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot()) MinimumPages = 1;
#endif
  if (UseMem32) {
    // WebAssembly 32-bit shared memory caps maximum pages at 65536 (4 GiB).
    // Treat 0 (unspecified/wasm64 default) or > 65536 as the 65536-page ceiling.
    const uint64_t MaxMem32Pages = (MemoryPages == 0 || MemoryPages > 65536u) ? 65536u : MemoryPages;
    const uint64_t MinMem32Pages = MinimumPages > MaxMem32Pages ? MaxMem32Pages : MinimumPages;
    if (!Builder.ImportSharedMemory32("env", "memory", static_cast<uint32_t>(MinMem32Pages),
                                      static_cast<uint32_t>(MaxMem32Pages))) {
      Result.Error = "Failed to define shared memory32 import";
      return Result;
    }
  } else {
    if (!Builder.ImportSharedMemory64("env", "memory", MinimumPages, MemoryPages)) {
      Result.Error = "Failed to define shared memory64 import";
      return Result;
    }
  }
  // Z2 W559: Cache BlockABIType template instead of rebuilding FunctionType vectors per region.
  static const CodeEmitter::FunctionType kBlockABIType = CodeEmitter::BlockABIType();
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(kBlockABIType);

  FEXCore::CPU::WasmSystemImports Imports {};
  Imports.DirectFlatGuestMemory = true;
  Imports.UseMem32Table32 = UseMem32;
  Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Imports.EnableMultiblock = EnableMultiblock;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (dispatch_snapshot()) Imports.DirectFlatGuestMemory = false;
  struct CachedSnapshotRuntime {
    FEXCore::CPU::BatchModuleCodeManager::Config Runtime {};
    FEXCore::CPU::WasmSystemImports TemplateImports {};
    bool Valid = false;
  };
  static const CachedSnapshotRuntime CachedRuntime = []() {
    CachedSnapshotRuntime C {};
    FEXCore::CPU::AddWasmRuntimeImports(C.Runtime);
    auto& T = C.TemplateImports;
    for (uint32_t i = 0; i < C.Runtime.FunctionImports.size(); ++i) {
      const auto& Import = C.Runtime.FunctionImports[i];
      const std::string_view Name {Import.Field.Buf, Import.Field.Len};
      if (Name == "WafexMemoryLoad") T.MemoryLoad = i;
      else if (Name == "WafexMemoryStore") T.MemoryStore = i;
      else if (Name == "WafexMemoryAtomic") T.MemoryAtomic = i;
      else if (Name == "WafexMemoryLoadVector") T.MemoryLoadVector = i;
      else if (Name == "WafexMemoryStoreVector") T.MemoryStoreVector = i;
      else if (Name == "WafexMemoryCAS128") T.MemoryCAS128 = i;
      else if (Name == "WafexMemoryBulkSet") T.MemoryBulkSet = i;
      else if (Name == "WafexMemoryBulkCopy") T.MemoryBulkCopy = i;
      else if (Name == "WafexSSEFloat32") T.SSEFloat32 = i;
      else if (Name == "WafexSSEFloat64") T.SSEFloat64 = i;
      else if (Name == "WafexSSEHalfConvert") T.SSEHalfConvert = i;
      else if (Name == "WafexSSEFMA32") T.SSEFMA32 = i;
      else if (Name == "WafexSSEFMA64") T.SSEFMA64 = i;
      else if (Name == "WafexCPUID") T.CPUID = i;
      else if (Name == "WafexXGetBV") T.XGetBV = i;
      else if (Name == "WafexCycleCounter") T.CycleCounter = i;
      else if (Name == "WafexProcessorID") T.ProcessorID = i;
      else if (Name == "WafexRandom") T.Random = i;
      else if (Name == "WafexSoftFloatBinary") T.SoftFloatBinary = i;
      else if (Name == "WafexSoftFloatConvert") T.SoftFloatConvert = i;
      else if (Name == "WafexSoftFloatFromInteger") T.SoftFloatFromInteger = i;
      else if (Name == "WafexSoftFloatToInteger") T.SoftFloatToInteger = i;
      else if (Name == "WafexSoftFloatUnary") T.SoftFloatUnary = i;
      else if (Name == "WafexSoftFloatCompare") T.SoftFloatCompare = i;
      else if (Name == "WafexLoadSegmentDescriptor") T.SegmentDescriptor = i;
    }
    C.Valid = T.MemoryLoad && T.MemoryStore && T.MemoryAtomic &&
              T.MemoryLoadVector && T.MemoryStoreVector &&
              T.SoftFloatBinary && T.SoftFloatConvert &&
              T.SoftFloatFromInteger && T.SoftFloatToInteger &&
              T.SoftFloatUnary && T.SoftFloatCompare;
    return C;
  }();
  const auto& Runtime = CachedRuntime.Runtime;
  if (memory_snapshot()) {
    if (!CachedRuntime.Valid) {
      Result.Error = "Missing memory or soft-float runtime imports";
      return Result;
    }
    if (HoistFastMemHelpers) {
      Imports.HoistFastMemHelpers = true;
      Imports.InlineExternalTLB = InlineExternalTLB;
      // Disjoint sentinel range strictly above Runtime.FunctionImports and
      // ResolveTailTarget sentinel (Runtime.FunctionImports.size()).
      Imports.HoistFastMemImportBase = static_cast<uint32_t>(Runtime.FunctionImports.size()) + 1u;
    }
    const auto& T = CachedRuntime.TemplateImports;
    Imports.MemoryLoad = T.MemoryLoad;
    Imports.MemoryStore = T.MemoryStore;
    Imports.MemoryAtomic = T.MemoryAtomic;
    Imports.MemoryLoadVector = T.MemoryLoadVector;
    Imports.MemoryStoreVector = T.MemoryStoreVector;
    Imports.MemoryCAS128 = T.MemoryCAS128;
    Imports.MemoryBulkSet = T.MemoryBulkSet;
    Imports.MemoryBulkCopy = T.MemoryBulkCopy;
    Imports.SSEFloat32 = T.SSEFloat32;
    Imports.SSEFloat64 = T.SSEFloat64;
    Imports.SSEHalfConvert = T.SSEHalfConvert;
    Imports.SSEFMA32 = T.SSEFMA32;
    Imports.SSEFMA64 = T.SSEFMA64;
    Imports.CPUID = T.CPUID;
    Imports.XGetBV = T.XGetBV;
    Imports.CycleCounter = T.CycleCounter;
    Imports.ProcessorID = T.ProcessorID;
    Imports.Random = T.Random;
    Imports.SoftFloatBinary = T.SoftFloatBinary;
    Imports.SoftFloatConvert = T.SoftFloatConvert;
    Imports.SoftFloatFromInteger = T.SoftFloatFromInteger;
    Imports.SoftFloatToInteger = T.SoftFloatToInteger;
    Imports.SoftFloatUnary = T.SoftFloatUnary;
    Imports.SoftFloatCompare = T.SoftFloatCompare;
    Imports.SegmentDescriptor = T.SegmentDescriptor;
  }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
  // Honor guest MXCSR rounding/DAZ/FTZ on x86-64 ExternalMM snapshots instead
  // of bypassing checks via NativeFloatMath (which silently breaks ROUND* /
  // DAZTest / CVT* whenever MXCSR != 0x1f80).
  Imports.NativeFloatMath = !(Arch == FEXCore::GuestArch::X86_64 && memory_snapshot());
#else
  Imports.NativeFloatMath = true;
#endif
  Imports.IsArm64Guest = (Arch == FEXCore::GuestArch::Arm64);
  Imports.IsX86Guest = (Arch == FEXCore::GuestArch::X86_64 || Arch == FEXCore::GuestArch::X86_32);
  Imports.UseRelaxedFma = UseRelaxedFma;
  if (EnableTailChaining) {
    if (!Builder.TryImportTable("env", "__indirect_function_table", 0)) {
      Result.Error = "Failed to import shared table64";
      return Result;
    }
    Imports.TailBlockType = BlockTypeIdx;
    Imports.EnablePrivateGlobalMIC = true;
    Imports.PrivateGlobalBase = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (memory_snapshot()) {
      // In memory_snapshot() mode, Builder imports only Compilation.UsedImports
      // in compact order. Use a disjoint sentinel id and keep DirectFunctionBaseIndex
      // unset so ImportTracker assigns compact indices matching Builder 1:1.
      Imports.ResolveTailTarget = static_cast<uint32_t>(Runtime.FunctionImports.size());
    } else
#endif
    {
      const auto ResolveIdx = Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx);
      if (!ResolveIdx) {
        Result.Error = "Failed to import WafexResolveTailTarget";
        return Result;
      }
      Imports.ResolveTailTarget = *ResolveIdx;
      Imports.DirectFunctionBaseIndex = *ResolveIdx + 1;
    }
#if WAFEX_HAS_PRERA_CIR3_E2E && !defined(WAFEX_SNAPSHOT_COMPILER)
    if (Impl_->HostStubSysImportsForTest) {
      using CodeEmitter::ValType;
      const uint32_t CpuidType = Builder.GetOrAddType({{ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}});
      const uint32_t SoftCmpType = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::V128, ValType::V128}, {ValType::I64}});
      if (const auto Idx = Builder.TryImportFunction("env", "WafexCPUID", CpuidType)) {
        Imports.CPUID = *Idx;
        Imports.DirectFunctionBaseIndex = *Idx + 1;
      }
      if (const auto Idx = Builder.TryImportFunction("env", "WafexSoftFloatCompare", SoftCmpType)) {
        Imports.SoftFloatCompare = *Idx;
        Imports.DirectFunctionBaseIndex = *Idx + 1;
      }
    }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
    // Standalone ExternalMM routes syscalls through the kernel trap boundary;
    // never emit inline ThreadDispatchRemoveCodeEntry getpid shortcuts.
    if (!memory_snapshot())
#endif
    if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
        Arch == FEXCore::GuestArch::X86_64) {
      Imports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
      Imports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
      if (Arch == FEXCore::GuestArch::X86_64) {
        Imports.InlineGetpidNrOffset =
            offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
        Imports.InlineGetpidNr = 39;
        Imports.InlineGetpidRipAdvance = 2;
      }
    }
  }

  GuestRegionSpec Spec {Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb};
  if (!LiveSpecGPRs.empty()) {
    Spec.LiveSpecGPRs.assign(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
  }
  FEXCore::CPU::Wasm64IRCompileResult Compilation;
  Impl::DirectCallSite CallSite {};
  std::vector<uint8_t> PreRAPayload;

  bool AlreadyTriedInlinedLeaf = false;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  auto TryEmitInlinedLeaf = [&]() -> bool {
  // H1-w306 (v1.9.40): Direct `call rel32` leaf inlining (same-page or 2-page via H1-w303).
  // Reuses CompileBatchRegionsExternalMM([Caller, Leaf, Cont]) with direct intra-module
  // return_call $Leaf and return_call $Cont while preserving literal `push fallthroughPC`
  // so any #PF inside the leaf sees exact RSP = RSP0 - 8 and [RSP] == fallthroughPC.
  if (memory_snapshot() && !Compat32 && EnableMultiblock && EnableTailChaining &&
      Arch == FEXCore::GuestArch::X86_64 && snapshot_branch_page_allowed() &&
      !snapshot_has_branch_page_request() &&
      Impl_->Thread && Impl_->Thread->FrontendDecoder) {
    if (CallSite.Instructions) {
      snapshot_record_h1_w306_attempt(0u);
      const uint32_t CallerInsns = CallSite.Instructions;
      const uint32_t CallerBytes = CallSite.Bytes;
      const uint64_t FallthroughPC = EntryPC + CallerBytes;
      const uint64_t TargetPC = CallSite.Target;
      {
        const uint64_t P1Base = EntryPC & ~4095ULL;
        const uint64_t TargetPage = TargetPC & ~4095ULL;
        const int64_t DeltaPages =
            static_cast<int64_t>(TargetPage >> 12) - static_cast<int64_t>(P1Base >> 12);
        const bool SamePage = (TargetPage == P1Base);
        const bool DeltaOk = SamePage || (DeltaPages >= -0x7fffffLL && DeltaPages <= 0x7fffffLL && DeltaPages != 0);
        if (DeltaOk) {
          uint64_t P2Base = 0;
          size_t P2Size = 0;
          const bool HasP2 = snapshot_get_page2(&P2Base, &P2Size);
          const uint8_t* P2Ptr = HasP2 ? snapshot_get_page2_ptr() : nullptr;
          if (SamePage || HasP2) {
            const uint8_t* LeafBuf = SamePage ? Code : P2Ptr;
            const uint64_t LeafBufBase = SamePage ? BasePC : P2Base;
            const size_t LeafBufSize = SamePage ? CodeSize : P2Size;
            const bool LeafInBuf =
                LeafBuf != nullptr && TargetPC >= LeafBufBase && TargetPC - LeafBufBase < LeafBufSize;
            if (LeafInBuf && (SamePage || TargetPage == P2Base)) {
              const size_t LeafStart = static_cast<size_t>(TargetPC - LeafBufBase);
              const size_t ScanLimit = std::min<size_t>(LeafBufSize - LeafStart, 48u);
              size_t RetEndOff = 0;
              for (size_t k = 0; k < ScanLimit; ++k) {
                const uint8_t b = LeafBuf[LeafStart + k];
                if (b == 0xE8u || b == 0x9Au || b == 0xCCu || b == 0xF4u || b == 0xFFu) break;
                if (b == 0x0Fu && k + 1u < ScanLimit &&
                    (LeafBuf[LeafStart + k + 1u] == 0x05u || LeafBuf[LeafStart + k + 1u] == 0x0Bu)) break;
                if (((b >= 0x70u && b <= 0x7Fu) || b == 0xEBu || (b >= 0xE0u && b <= 0xE3u)) &&
                    k + 1u < ScanLimit && static_cast<int8_t>(LeafBuf[LeafStart + k + 1u]) < 0) break;
                if (b == 0xC3u) { RetEndOff = k + 1u; break; }
              }
              const bool ContInP1 =
                  FallthroughPC >= BasePC && FallthroughPC - BasePC < CodeSize;
              if (RetEndOff > 0 && ContInP1) {
                const uint32_t ContMax = (CallerInsns + 12u < 64u) ? (64u - CallerInsns - 12u) : 0u;
                if (ContMax >= 1u) {
                  GuestRegionSpec LeafRegions[3] {};
                  LeafRegions[0] = {Code, CodeSize, BasePC, EntryPC, CallerInsns, false, false};
                  LeafRegions[1] = {LeafBuf + LeafStart, RetEndOff, TargetPC, TargetPC, 12u, false, false};
                  LeafRegions[1].AllowedReturnTargets.push_back(FallthroughPC);
                  LeafRegions[2] = {Code, CodeSize, BasePC, FallthroughPC, ContMax, false, true};
                  const bool PrevOmit = g_inline_leaf_omit_epoch;
                  g_inline_leaf_omit_epoch = true;
                  snapshot_record_h1_w306_attempt(1u);
                  snapshot_begin_leaf_batch();
                  const auto LeafMod = CompileBatchRegionsExternalMM(
                      Arch, std::span<const GuestRegionSpec>(LeafRegions, 3), MemoryPages,
                      /*EnableTailChaining=*/true, /*EnableDirectModuleCalls=*/true,
                      AddressMode, HoistFastMemHelpers, /*ElideStraightlineBudgetCheck=*/false,
                      /*EnableMultiblock=*/true, InlineExternalTLB, Compat32,
                      snapshot_reset_batch_region);
                  snapshot_end_leaf_batch();
                  g_inline_leaf_omit_epoch = PrevOmit;
                  if (LeafMod.Success && LeafMod.RegionCount == 3u &&
                      LeafMod.DecodedInstructions.size() == 3u &&
                      LeafMod.DecodedInstructions[1] > 0u && LeafMod.DecodedInstructions[1] <= 12u &&
                      LeafMod.WasmModuleBytes.size() <= 50000u &&
                      LeafMod.DecodedBytes.size() == 3u &&
                      CallerInsns + LeafMod.DecodedInstructions[1] + LeafMod.DecodedInstructions[2] <= 64u) {
                    auto Bytes = LeafMod.WasmModuleBytes;
                    size_t pos = 8;
                    auto ReadUleb = [&](size_t& p) -> uint32_t {
                      uint32_t v = 0, sh = 0;
                      while (p < Bytes.size()) {
                        uint8_t x = Bytes[p++];
                        v |= uint32_t{x & 0x7fu} << sh;
                        if (!(x & 0x80u)) break;
                        sh += 7u;
                      }
                      return v;
                    };
                    bool Renamed = false;
                    while (pos < Bytes.size()) {
                      const uint8_t sid = Bytes[pos++];
                      const size_t szPos = pos;
                      const uint32_t ssz = ReadUleb(pos);
                      const size_t bStart = pos;
                      const size_t bEnd = bStart + ssz;
                      if (sid == 7u && bEnd <= Bytes.size()) {
                        // Rewrite Export section to strictly 1 export ("run" -> b0 / FirstRegionFuncIndex)
                        // so snapshot-block.mjs's single-entry ABI contract accepts the module unchanged.
                        std::vector<uint8_t> NewSec;
                        NewSec.push_back(1u); // export count = 1
                        NewSec.push_back(3u); // name len = 3
                        NewSec.push_back('r');
                        NewSec.push_back('u');
                        NewSec.push_back('n');
                        NewSec.push_back(0u); // func export kind
                        uint32_t fnIdx = LeafMod.FirstRegionFuncIndex;
                        do {
                          uint8_t x = static_cast<uint8_t>(fnIdx & 0x7fu);
                          fnIdx >>= 7u;
                          if (fnIdx) x |= 0x80u;
                          NewSec.push_back(x);
                        } while (fnIdx);
                        std::vector<uint8_t> SecLen;
                        uint32_t newSz = static_cast<uint32_t>(NewSec.size());
                        do {
                          uint8_t x = static_cast<uint8_t>(newSz & 0x7fu);
                          newSz >>= 7u;
                          if (newSz) x |= 0x80u;
                          SecLen.push_back(x);
                        } while (newSz);
                        Bytes.erase(Bytes.begin() + static_cast<ptrdiff_t>(szPos),
                                    Bytes.begin() + static_cast<ptrdiff_t>(bEnd));
                        Bytes.insert(Bytes.begin() + static_cast<ptrdiff_t>(szPos),
                                     SecLen.begin(), SecLen.end());
                        Bytes.insert(Bytes.begin() + static_cast<ptrdiff_t>(szPos + SecLen.size()),
                                     NewSec.begin(), NewSec.end());
                        Renamed = true;
                        break;
                      }
                      pos = bEnd;
                    }
                    if (Renamed) {
                      if (!SamePage) {
                        snapshot_record_used_page2(
                            P2Base, static_cast<uint32_t>(TargetPC - P2Base),
                            static_cast<uint32_t>(RetEndOff));
                      }
                      Result.Success = true;
                      Result.Error.clear();
                      Result.WasmModuleBytes = std::move(Bytes);
                      Result.DecodedInstructions =
                          CallerInsns + LeafMod.DecodedInstructions[1] + LeafMod.DecodedInstructions[2];
                      Result.DecodedBytes = CallerBytes + LeafMod.DecodedBytes[2];
                      return true;
                    }
                  }
                  snapshot_record_h1_w306_attempt(2u);
                } else {
                  snapshot_record_h1_w306_attempt(3u);
                }
              } else {
                snapshot_record_h1_w306_attempt(3u);
              }
            } else {
              snapshot_record_h1_w306_attempt(3u);
            }
          } else {
            snapshot_record_h1_w306_attempt(3u);
          }
        } else {
          snapshot_record_h1_w306_attempt(3u);
        }
      }
    }
  }
    return false;
  };
#endif

#if WAFEX_HAS_PRERA_CIR3_E2E
  struct BuiltinPreRACtx {
    PreRACir3ModeOptions Opts {};
    std::string RejectReason;
    std::string RejectOpName;
  } BuiltinCtx {Impl_->PreRACir3Mode, {}, {}};

  struct AutoProbeGuard {
    GuestIRCompiler::Impl* ImplPtr {nullptr};
    PreRAColdProbeFn PrevHook {nullptr};
    void* PrevUD {nullptr};
    ~AutoProbeGuard() {
      if (ImplPtr) {
        ImplPtr->PreRAProbe = PrevHook;
        ImplPtr->PreRAProbeUserData = PrevUD;
      }
    }
  } AutoGuard {nullptr, nullptr, nullptr};

  if (Impl_->PreRACir3Mode.Enabled && Impl_->PreRAProbe == nullptr) {
    auto BuiltinProbe = +[](const FEXCore::IR::IRListView& PreRAView,
                            uint64_t ProbeEntryPC,
                            uint32_t ProbeDecodedBytes,
                            void* UD) -> PreRAColdProbeResult {
      auto* C = static_cast<BuiltinPreRACtx*>(UD);
      Wafex::ColdIR::ColdIR2BExportInput In {};
      In.EntryRIP = ProbeEntryPC;
      In.GuestCodeBytes = ProbeDecodedBytes;
      In.ExpectedGuestInsns = 0u;
      In.CodePageWritable = C->Opts.CodePageWritable;
      In.ReadOnlyMemory = C->Opts.ReadOnlyMemory;
      In.HasTrapFlag = C->Opts.HasTrapFlag;
      auto Exp = Wafex::ColdIR::ExportPreRAToCIR3(PreRAView, In);
      if (Exp.Success && !Exp.Cir3Bytes.empty()) {
        return {true, std::move(Exp.Cir3Bytes)};
      }
      C->RejectReason = std::move(Exp.RejectReason);
      C->RejectOpName = std::move(Exp.RejectOpName);
      return {false, {}};
    };
    AutoGuard.ImplPtr = Impl_.get();
    AutoGuard.PrevHook = Impl_->PreRAProbe;
    AutoGuard.PrevUD = Impl_->PreRAProbeUserData;
    Impl_->PreRAProbe = BuiltinProbe;
    Impl_->PreRAProbeUserData = &BuiltinCtx;
  }

  // Zero-copy exact-match reuse key view (shared by producer store and consumer lookup).
  ColdFrontendReuseKeyView ReuseView {};
  const bool IsPreRAColdProbe =
      Impl_->PreRACir3Mode.Enabled || AutoGuard.ImplPtr != nullptr || Impl_->PreRAProbe != nullptr;
  const bool NeedReuseView =
      (Impl_->ReuseSession != nullptr || Impl_->ReuseCache != nullptr) &&
      Code != nullptr && CodeSize > 0 &&
      CodeSize <= UINT32_MAX && Arch == FEXCore::GuestArch::X86_64 &&
      (IsPreRAColdProbe ||
       Impl_->ReuseCache != nullptr ||
       Impl_->ReuseExactFrontendCapture ||
       Impl_->ReuseDiffPCFrontendReuse ||
       (Impl_->ReuseSession != nullptr && Impl_->ReuseSession->MayContainEntryPC(EntryPC)));
  const bool CanUseReuse = NeedReuseView;
  if (CanUseReuse) {
    ReuseView.GuestArch = static_cast<uint8_t>(Arch);
    ReuseView.EntryPC = EntryPC;
    ReuseView.BasePC = BasePC;
    ReuseView.RegionCodeSize = static_cast<uint32_t>(CodeSize);
    ReuseView.DecodedBytes = static_cast<uint32_t>(CodeSize);
    ReuseView.HasPage2 = false;
    ReuseView.Page2Base = 0u;
    ReuseView.Page2Size = 0u;
#if defined(WAFEX_SNAPSHOT_COMPILER)
    uint64_t P2Base = 0;
    size_t P2Size = 0;
    if (snapshot_branch_page_allowed() && snapshot_get_page2(&P2Base, &P2Size)) {
      ReuseView.HasPage2 = true;
      ReuseView.Page2Base = P2Base;
      ReuseView.Page2Size = static_cast<uint32_t>(P2Size);
      ReuseView.Page2BytesPtr = snapshot_get_page2_ptr();
      ReuseView.Page2BytesSize = P2Size;
    }
#endif
    ReuseView.GuestBytesPtr = Code;
    ReuseView.GuestBytesSize = CodeSize;
    ReuseView.MaxInstructions = MaxInstructions;
    // Independent producer & consumer safety gate for the narrow 32 -> 64
    // budget exception (no speculative GPRs, alternate ISA, TF, or debugger).
    ReuseView.BudgetContextSafe =
        !IsThumb && LiveSpecGPRs.empty() && !Compat32 &&
        !Impl_->PreRACir3Mode.HasTrapFlag &&
        !FEXCore::Context::BLOCK_DEBUGGING &&
        !Impl_->CtxImpl->Config.SingleStepConfig() &&
        !Impl_->CtxImpl->Config.GdbServer() &&
        Impl_->Thread && Impl_->Thread->CurrentFrame &&
        !Impl_->Thread->CurrentFrame->State.flags[FEXCore::X86State::RFLAG_TF_RAW_LOC];
    ReuseView.BudgetMemoryPages = MemoryPages;
    ReuseView.Compat32 = Compat32;
    ReuseView.EnableMultiblock = EnableMultiblock;
    ReuseView.EnableTailChaining = EnableTailChaining;
    ReuseView.HoistFastMemHelpers = HoistFastMemHelpers;
    ReuseView.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck;
    ReuseView.InlineExternalTLB = InlineExternalTLB;
    ReuseView.ReadOnlyMemory = Impl_->PreRACir3Mode.ReadOnlyMemory;
    ReuseView.TrapFlagOrSingleStep = Impl_->PreRACir3Mode.HasTrapFlag;
    ReuseView.AddressMode = static_cast<uint8_t>(AddressMode);
    ReuseView.DispatchMode = 0u;
    ReuseView.RegionKind = EnableMultiblock ? FrontendRegionKind::MultiBlockJIT
                                           : FrontendRegionKind::SingleBlockJIT;
    ReuseView.CodePageEpoch = Impl_->ReuseCodePageEpoch;
    ReuseView.PageAuthFlags = Impl_->ReusePageAuthFlags;
    ReuseView.SessionId = Impl_->ReuseSessionId;
  }

  bool ReusedFromCache = false;
  if (CanUseReuse && !Impl_->PreRACir3Mode.Enabled && AutoGuard.ImplPtr == nullptr &&
      Impl_->PreRAProbe == nullptr) {
    thread_local CapturedIRListSnapshot DiffPCScratchSnap {};
    CapturedIRListSnapshot& Snap = DiffPCScratchSnap;
    std::optional<FEXCore::IR::IRListView> RepeatableView {};
    ColdFrontendSnapshotMeta OutMeta {};
    ReuseRejectReason Reason = ReuseRejectReason::None;
    bool GotSnap = false;
    bool GotRepeatable = false;
    if (Impl_->ReuseSession != nullptr) {
      if (Impl_->ReuseSession->MayContainEntryPC(EntryPC)) {
        if (Impl_->ReuseExactFrontendCapture) {
          GotRepeatable = Impl_->ReuseSession->TryReuseExactRepeatableView(
              ReuseView, RepeatableView, OutMeta, Reason);
        }
        if (!GotRepeatable) {
          GotRepeatable = Impl_->ReuseSession->TryReuseCommonFrontendRepeatableView(
              ReuseView, RepeatableView, OutMeta, Reason);
        }
      }
      if (!GotRepeatable && Impl_->ReuseDiffPCFrontendReuse && EnableMultiblock &&
          Impl_->ReuseSession->MayContainContentPrefix(Code, CodeSize)) {
        const FrontendPCRebindPolicy PiePol{
            /*AllowRipRelativeData=*/true,
            /*AllowExact64Call=*/true,
            /*AllowSyscall=*/false,
            /*AllowInSpanInlinedCall=*/Impl_->ReuseInSpanInlinedCall};
        GotSnap = Impl_->ReuseSession->TryReuseByContentBlindDifferentPCView(
            ReuseView, Snap, OutMeta, Reason, &PiePol);
      }
    } else {
      ColdFrontendReuseKey LegacyKey {};
      LegacyKey.GuestArch = ReuseView.GuestArch;
      LegacyKey.EntryPC = ReuseView.EntryPC;
      LegacyKey.BasePC = ReuseView.BasePC;
      LegacyKey.RegionCodeSize = ReuseView.RegionCodeSize;
      LegacyKey.DecodedBytes = ReuseView.DecodedBytes;
      LegacyKey.HasPage2 = ReuseView.HasPage2;
      LegacyKey.Page2Base = ReuseView.Page2Base;
      LegacyKey.Page2Size = ReuseView.Page2Size;
      LegacyKey.GuestBytes.assign(Code, Code + CodeSize);
      LegacyKey.MaxInstructions = ReuseView.MaxInstructions;
      LegacyKey.BudgetContextSafe = ReuseView.BudgetContextSafe;
      LegacyKey.BudgetMemoryPages = ReuseView.BudgetMemoryPages;
      LegacyKey.Compat32 = ReuseView.Compat32;
      LegacyKey.EnableMultiblock = ReuseView.EnableMultiblock;
      LegacyKey.EnableTailChaining = ReuseView.EnableTailChaining;
      LegacyKey.HoistFastMemHelpers = ReuseView.HoistFastMemHelpers;
      LegacyKey.ElideStraightlineBudgetCheck = ReuseView.ElideStraightlineBudgetCheck;
      LegacyKey.InlineExternalTLB = ReuseView.InlineExternalTLB;
      LegacyKey.ReadOnlyMemory = ReuseView.ReadOnlyMemory;
      LegacyKey.TrapFlagOrSingleStep = ReuseView.TrapFlagOrSingleStep;
      LegacyKey.AddressMode = ReuseView.AddressMode;
      LegacyKey.DispatchMode = ReuseView.DispatchMode;
      LegacyKey.RegionKind = ReuseView.RegionKind;
      LegacyKey.CodePageEpoch = ReuseView.CodePageEpoch;
      LegacyKey.PageAuthFlags = ReuseView.PageAuthFlags;
      LegacyKey.SessionId = ReuseView.SessionId;
      ColdFrontendArtifact CachedArt {};
      if (Impl_->ReuseCache->TakeCommonFrontend(LegacyKey, CachedArt, Reason)) {
        GotSnap = CapturedIRListSnapshot::RestoreFromArtifact(CachedArt, Snap);
        OutMeta.DecodedInstructions = Snap.DecodedInstructions;
        OutMeta.ExactExceptionBoundaryPC = Snap.ExactExceptionBoundaryPC;
        OutMeta.VerifiedSnapshotReads = Snap.VerifiedSnapshotReads;
        OutMeta.VerifiedMarkerCount = Snap.VerifiedMarkerCount;
        OutMeta.MultiblockClosed = Snap.MultiblockClosed;
      }
    }
    const uint32_t ExactDecodedBytes =
        ((GotRepeatable || GotSnap) && OutMeta.ExactExceptionBoundaryPC > EntryPC &&
         OutMeta.ExactExceptionBoundaryPC - EntryPC <= CodeSize)
            ? static_cast<uint32_t>(OutMeta.ExactExceptionBoundaryPC - EntryPC)
            : 0u;
    const bool ViewPostRA = GotRepeatable
        ? (RepeatableView.has_value() && RepeatableView->PostRA())
        : (GotSnap && Snap.WasPostRA);
    const uint32_t ViewInsns = GotRepeatable ? OutMeta.DecodedInstructions : Snap.DecodedInstructions;
    if (ViewPostRA && ExactDecodedBytes > 0u) {
      bool BoundSnapshot = true;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      BoundSnapshot = bind_snapshot(BasePC, Code, CodeSize);
      if (BoundSnapshot) {
        reset_snapshot_markers();
        set_snapshot_marker_base(EntryPC);
        set_snapshot_decoded_end(ExactDecodedBytes);
        set_isolated_rmw((OutMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0u);
        set_isolated_split_store((OutMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedSplitStore) != 0u);
      }
      if (BoundSnapshot && OutMeta.CallSiteInsns != 0u && EnableMultiblock &&
          EnableTailChaining && memory_snapshot() && snapshot_branch_page_allowed()) {
        CallSite = {OutMeta.CallSiteInsns, OutMeta.CallSiteBytes, OutMeta.CallSiteTarget};
        if (snapshot_try_request_branch_page(CallSite.Target)) {
          return Result;
        }
      }
#endif
      if (BoundSnapshot) {
        auto RestoredView = GotRepeatable ? *RepeatableView : Snap.RestoreIRListView();
#if defined(WAFEX_SNAPSHOT_COMPILER)
        if (CallSite.Instructions != 0u) {
          // Z2 W549: Try H1-w306 leaf-inlining BEFORE running caller-only
          // CollectIRTelemetry(markers)/CompileWasm64IR so we skip the discarded
          // double-compile completely while reporting honest non-reused counts
          // (zero relaxation to main.cpp:750).
          AlreadyTriedInlinedLeaf = true;
          if (TryEmitInlinedLeaf()) {
            CollectIRTelemetry(RestoredView, Result.Telemetry, true, ViewInsns, false);
            snapshot_inc_h1_w306_skipped_double_compile();
            Result.Telemetry.PostRA = true;
            Result.Telemetry.ReusedFrontendIR = false;
            Result.Telemetry.FrontendDecodeCount += 3u;
            Result.Telemetry.RARunCount += 3u;
            return Result;
          }
          // Declined leaf: restore snapshot binding & marker state before
          // CollectIRTelemetry(EmitSnapshotMarkers=true) repopulates offsets[].
          (void)bind_snapshot(BasePC, Code, CodeSize);
          reset_snapshot_markers();
          set_snapshot_marker_base(EntryPC);
          set_snapshot_decoded_end(ExactDecodedBytes);
          set_isolated_rmw((OutMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0u);
          set_isolated_split_store((OutMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedSplitStore) != 0u);
        }
        CollectIRTelemetry(RestoredView, Result.Telemetry, true, ViewInsns, true);
#else
        CollectIRTelemetry(RestoredView, Result.Telemetry, true, ViewInsns, false);
#endif
        auto BlockImports = Imports;
        if (Impl_->Thread && Impl_->Thread->CurrentFrame) {
          BlockImports.NamedVectorConstants = Impl_->Thread->CurrentFrame->Pointers.NamedVectorConstants;
        }
        Compilation = FEXCore::CPU::CompileWasm64IR(
            RestoredView, EntryPC, false, std::nullopt, BlockImports,
            FEXCore::IR::OpSize::i64Bit);
        Result.DecodedInstructions = ViewInsns;
        Result.DecodedBytes = ExactDecodedBytes;
        Result.Telemetry.PostRA = true;
        Result.Telemetry.ReusedFrontendIR = true;
        Result.Telemetry.FrontendDecodeCount = 0u;
        Result.Telemetry.RARunCount = 0u;
        Result.Telemetry.VerifiedSnapshotReads = OutMeta.VerifiedSnapshotReads;
        Result.Telemetry.VerifiedMarkerCount = OutMeta.VerifiedMarkerCount;
        ReusedFromCache = true;
      }
    }
  }

  if (!ReusedFromCache) {
    if (!Impl_->CompileSingleRegionIR(
            Arch, Spec, Imports,
            Result.DecodedInstructions, &Result.Telemetry, Compilation, Result.Error,
            EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &Result.DecodedBytes, Compat32,
            EnableTailChaining ? &CallSite : nullptr,
            Impl_->PreRAProbe != nullptr ? &PreRAPayload : nullptr,
            CanUseReuse ? &ReuseView : nullptr)) {
      return Result;
    }
    if (!BuiltinCtx.RejectReason.empty()) {
      Result.PreRARejectReason = std::move(BuiltinCtx.RejectReason);
      Result.PreRARejectOpName = std::move(BuiltinCtx.RejectOpName);
    }
    if (Result.Telemetry.ShortCircuitedBeforeRA) {
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
      if (auto* Dest = snapshot_cold_destination(); Dest != nullptr) {
        *Dest = PreRAPayload;
      }
#endif
      Result.Success = true;
      Result.ShortCircuitedBeforeRA = true;
      Result.PreRAPayloadBytes = std::move(PreRAPayload);
      return Result;
    }
  }
#else
  if (!Impl_->CompileSingleRegionIR(
          Arch, Spec, Imports,
          Result.DecodedInstructions, &Result.Telemetry, Compilation, Result.Error,
          EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &Result.DecodedBytes, Compat32,
          EnableTailChaining ? &CallSite : nullptr,
          Impl_->PreRAProbe != nullptr ? &PreRAPayload : nullptr)) {
    return Result;
  }
  if (Result.Telemetry.ShortCircuitedBeforeRA) {
    Result.Success = true;
    Result.ShortCircuitedBeforeRA = true;
    Result.PreRAPayloadBytes = std::move(PreRAPayload);
    return Result;
  }
#endif
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  if (const auto* Dest = snapshot_cold_destination(); Dest && !Dest->empty()) {
    Result.Success = true;
    return Result;
  }
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (!AlreadyTriedInlinedLeaf && TryEmitInlinedLeaf()) {
    return Result;
  }
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot()) {
    static constexpr const char* kHoistableFastMemNames[12] = {
      "WafexFastMemLoad8",
      "WafexFastMemLoad16",
      "WafexFastMemLoad32",
      "WafexFastMemLoad64",
      "WafexFastMemLoad128",
      "WafexFastMemStore8",
      "WafexFastMemStore16",
      "WafexFastMemStore32",
      "WafexFastMemStore64",
      "WafexFastMemStore128",
      "WafexFastMemProbeReadSpan",
      "WafexFastMemProbeWriteSpan",
    };
    auto MakeHoistableFastMemType = [](uint32_t Slot) -> CodeEmitter::FunctionType {
      using VT = CodeEmitter::ValType;
      if (Slot <= 3u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64, VT::I32}};
      }
      if (Slot == 4u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::V128, VT::I32}};
      }
      if (Slot <= 8u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      }
      if (Slot == 9u) {
        return {{VT::I64, VT::V128, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      }
      return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    };
    for (uint32_t i : Compilation.UsedImports) {
      if (EnableTailChaining && Imports.ResolveTailTarget && i == *Imports.ResolveTailTarget) {
        if (!Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx)) {
          Result.Error = "Failed to import WafexResolveTailTarget";
          return Result;
        }
        continue;
      }
      if (Imports.HoistFastMemHelpers && Imports.HoistFastMemImportBase &&
          i >= *Imports.HoistFastMemImportBase &&
          i < *Imports.HoistFastMemImportBase + 12u) {
        const uint32_t Slot = i - *Imports.HoistFastMemImportBase;
        const uint32_t TypeIdx = Builder.GetOrAddType(MakeHoistableFastMemType(Slot));
        if (!Builder.TryImportFunction("env", kHoistableFastMemNames[Slot], TypeIdx)) {
          Result.Error = "Failed to import hoisted FastMem helper";
          return Result;
        }
        continue;
      }
      if (i != Imports.MemoryLoad && i != Imports.MemoryStore && i != Imports.MemoryAtomic &&
          i != Imports.MemoryLoadVector && i != Imports.MemoryStoreVector &&
          i != Imports.MemoryCAS128 && i != Imports.MemoryBulkSet && i != Imports.MemoryBulkCopy &&
          i != Imports.SSEFloat32 && i != Imports.SSEFloat64 && i != Imports.SSEHalfConvert &&
          i != Imports.SSEFMA32 && i != Imports.SSEFMA64 &&
          i != Imports.CPUID && i != Imports.XGetBV && i != Imports.CycleCounter &&
          i != Imports.ProcessorID && i != Imports.Random &&
          i != Imports.SoftFloatBinary && i != Imports.SoftFloatConvert &&
          i != Imports.SoftFloatFromInteger && i != Imports.SoftFloatToInteger &&
          i != Imports.SoftFloatUnary && i != Imports.SoftFloatCompare &&
          i != Imports.SegmentDescriptor) {
        Result.Error = "Unexpected snapshot runtime import";
        return Result;
      }
      const auto& Import = Runtime.FunctionImports[i];
      if (!Builder.TryImportFunction(Import.Module.Buf, Import.Field.Buf, Builder.GetOrAddType(Import.Type))) {
        Result.Error = "Cannot import memory runtime helper";
        return Result;
      }
    }
  }
#endif
  const uint64_t ProfFinStart = FEXCore::CPU::ActiveCompilePhaseProfile() ? FEXCore::CPU::PhaseProfileNowNs() : 0;
  const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
  if (!Builder.ExportFunction(FuncIdx, CodeEmitter::WasmName {"run"})) {
    Result.Error = "Failed to export run function";
    return Result;
  }
  const CodeEmitter::WasmFunctionBody Body {
      Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  if (!Builder.SetCodeBodyRef(FuncIdx, Body)) {
    Result.Error = "Failed to set compiled Wasm64 body";
    return Result;
  }
  for (const auto& Helper : Compilation.InternalHelpers) {
    const uint32_t HelperTypeIdx = Builder.GetOrAddType(Helper.Type);
    const uint32_t HelperIdx = Builder.AddFunction(HelperTypeIdx);
    const CodeEmitter::WasmFunctionBody HelperBody {Helper.Body.data(), Helper.Body.size()};
    if (!Builder.SetCodeBodyRef(HelperIdx, HelperBody)) {
      Result.Error = "Failed to set compiled Wasm64 internal helper body";
      return Result;
    }
  }

  // C3-w114: Init private MIC globals to UINT64_C(0x100000000) (low-32 == 0),
  // a sentinel forbidden by SnapshotDispatch.c:307, ExternalCodeCacheFreestanding.c:293,
  // and TailCache.h, so hot MIC hit paths can drop the redundant `i64.eqz; br_if` epoch check.
  if (Compilation.PrivateGlobalCount == 0u) {
    const auto ModuleView = Builder.FinalizeWithGlobalsView({});
    Result.WasmModuleBytes.resize(ModuleView.size());
    if (!ModuleView.empty()) {
      std::memcpy(Result.WasmModuleBytes.data(), ModuleView.data(), ModuleView.size());
    }
  } else {
    // Z2 W533: Grow-only PrivateGlobals template (every entry is identical sentinel 0x100000000).
    thread_local std::vector<CodeEmitter::ModuleBuilder::GlobalDef> PrivateGlobals;
    if (PrivateGlobals.size() < Compilation.PrivateGlobalCount) {
      PrivateGlobals.resize(
          Compilation.PrivateGlobalCount, {CodeEmitter::ValType::I64, UINT64_C(0x100000000)});
    }
    const auto ModuleView = Builder.FinalizeWithGlobalsView(
        std::span<const CodeEmitter::ModuleBuilder::GlobalDef>(
            PrivateGlobals.data(), Compilation.PrivateGlobalCount));
    Result.WasmModuleBytes.resize(ModuleView.size());
    if (!ModuleView.empty()) {
      std::memcpy(Result.WasmModuleBytes.data(), ModuleView.data(), ModuleView.size());
    }
  }
  if (CacheActive) {
    (void)BlockCache.Store(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes);
  }
  if (auto* FinProf = FEXCore::CPU::ActiveCompilePhaseProfile()) {
    FinProf->FinalizeNs += FEXCore::CPU::PhaseProfileNowNs() - ProfFinStart;
    ++FinProf->Calls;
  }
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegions(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    bool StaticAOT,
    bool AllowSkipFailed) {
  GuestBatchCompileResult Result;
  Result.Arch = Arch;
  Result.RegionCount = static_cast<uint32_t>(Regions.size());

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  if (Regions.empty()) {
    Result.Error = "Empty batch region list";
    return Result;
  }

  BatchCaptureState Capture;

  FEXCore::CPU::BatchModuleCodeManager::Config MgrCfg;
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(Regions.size());
  MgrCfg.MaximumMemoryPages = MemoryPages;
  MgrCfg.Commit = BatchCaptureState::Commit;
  MgrCfg.UserData = &Capture;
  if (EnableTailChaining) {
    FEXCore::CPU::BatchModuleCodeManager::FunctionImport TailImport;
    TailImport.Module = CodeEmitter::WasmName{"env"};
    TailImport.Field = CodeEmitter::WasmName{"WafexResolveTailTarget"};
    TailImport.Type = CodeEmitter::BlockABIType();
    MgrCfg.FunctionImports.push_back(TailImport);
  }

  FEXCore::CPU::WasmSystemImports BaseImports {};
  BaseImports.DirectFlatGuestMemory = true;
  BaseImports.NativeFloatMath = true;
  {
    static const bool UseRelaxedFma = []() {
      const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
      return !(DisableFma && DisableFma[0] == '1');
    }();
    BaseImports.UseRelaxedFma = UseRelaxedFma;
  }
  BaseImports.OmitDirectModuleEpochCheck = EnableTailChaining && EnableDirectModuleCalls && StaticAOT;

  uint32_t InitialDefinedIdx = 0;
  {
    FEXCore::CPU::BatchModuleCodeManager ProbeMgr{MgrCfg};
    InitialDefinedIdx = ProbeMgr.NextDefinedFunctionIndex().value_or(0);
    if (EnableTailChaining) {
      BaseImports.ResolveTailTarget = ProbeMgr.FindFunctionImport("env", "WafexResolveTailTarget");
      BaseImports.TailBlockType = ProbeMgr.TailBlockTypeIndex();
      if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
          Arch == FEXCore::GuestArch::X86_64) {
        BaseImports.InlineArm64GetpidOffset =
            offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
        BaseImports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
        if (Arch == FEXCore::GuestArch::X86_64) {
          BaseImports.InlineGetpidNrOffset =
              offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
          BaseImports.InlineGetpidNr = 39;
          BaseImports.InlineGetpidRipAdvance = 2;
        }
      }
    }
  }

  std::vector<GuestRegionSpec> ActiveRegions;
  std::vector<uint32_t> ActiveIndices;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;
  std::vector<size_t> ExpectedHelperCounts;
  if (AllowSkipFailed || (EnableDirectModuleCalls && Regions.size() > 1)) {
    ActiveRegions.reserve(Regions.size());
    ActiveIndices.reserve(Regions.size());
    DirectTargets.reserve(Regions.size());
    ExpectedHelperCounts.reserve(Regions.size());
    uint32_t NextIdx = InitialDefinedIdx;
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      const auto& Region = Regions[idx];
      FEXCore::CPU::WasmSystemImports Pass1Imports = BaseImports;
      Pass1Imports.DirectFunctionBaseIndex = NextIdx;
      uint32_t Decoded = 0;
      FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
      std::string RegionErr;
      if (!Impl_->CompileSingleRegionIR(
              Arch, Region, Pass1Imports,
              Decoded, nullptr, Pass1Comp, RegionErr) ||
          Pass1Comp.FunctionBody.empty()) {
        if (AllowSkipFailed) {
          ++Result.SkippedRegions;
          continue;
        }
        Result.Error = RegionErr.empty() ? "Batch region compilation failed" : std::move(RegionErr);
        return Result;
      }
      ActiveRegions.push_back(Region);
      ActiveIndices.push_back(idx);
      if (EnableDirectModuleCalls) {
        DirectTargets.push_back({Region.EntryPC, NextIdx});
        if (Region.IsReturnTarget) {
          DirectReturnTargets.push_back({Region.EntryPC, NextIdx});
        }
      }
      ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
      NextIdx += 1u + static_cast<uint32_t>(Pass1Comp.InternalHelpers.size());
    }
    if (ActiveRegions.empty()) {
      Result.Error = "All regions failed compilation";
      return Result;
    }
    if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
      std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      BaseImports.DirectModuleTargets = DirectTargets;
      BaseImports.DirectModuleReturnTargets = DirectReturnTargets;
    } else {
      DirectTargets.clear();
      DirectReturnTargets.clear();
    }
  } else {
    ActiveRegions.assign(Regions.begin(), Regions.end());
    ActiveIndices.resize(Regions.size());
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      ActiveIndices[idx] = idx;
    }
  }

  Result.RegionCount = static_cast<uint32_t>(ActiveRegions.size());
  Capture.ExpectedCount = ActiveRegions.size();
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(ActiveRegions.size());
  FEXCore::CPU::BatchModuleCodeManager Manager{MgrCfg};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  Result.DecodedInstructions.reserve(ActiveRegions.size());
  for (size_t i = 0; i < ActiveRegions.size(); ++i) {
    const auto& Region = ActiveRegions[i];
    FEXCore::CPU::WasmSystemImports RegionImports = BaseImports;
    RegionImports.DirectFunctionBaseIndex = Manager.NextDefinedFunctionIndex();
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredReturnTargets;
    if (!Region.AllowedReturnTargets.empty() && !DirectReturnTargets.empty()) {
      for (const auto& T : DirectReturnTargets) {
        if (std::find(Region.AllowedReturnTargets.begin(), Region.AllowedReturnTargets.end(), T.GuestRIP) !=
            Region.AllowedReturnTargets.end()) {
          FilteredReturnTargets.push_back(T);
        }
      }
      RegionImports.DirectModuleReturnTargets = FilteredReturnTargets;
    }
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredIndirectTargets;
    if (!Region.AllowedIndirectTargets.empty() && !DirectTargets.empty()) {
      for (const auto& T : DirectTargets) {
        if (std::find(Region.AllowedIndirectTargets.begin(), Region.AllowedIndirectTargets.end(), T.GuestRIP) !=
            Region.AllowedIndirectTargets.end()) {
          FilteredIndirectTargets.push_back(T);
          if (FilteredIndirectTargets.size() >= 4) break;
        }
      }
      std::sort(FilteredIndirectTargets.begin(), FilteredIndirectTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      RegionImports.DirectModuleIndirectTargets = FilteredIndirectTargets;
    }

    uint32_t Decoded = 0;
    FEXCore::CPU::Wasm64IRCompileResult Compilation;
    if (!Impl_->CompileSingleRegionIR(
            Arch, Region, RegionImports,
            Decoded, nullptr, Compilation, Result.Error)) {
      return Result;
    }
    if (!ExpectedHelperCounts.empty() && Compilation.InternalHelpers.size() != ExpectedHelperCounts[i]) {
      Result.Error = "Internal helper count changed between batch pass 1 and pass 2";
      return Result;
    }
    Result.DecodedInstructions.push_back(Decoded);

    std::vector<FEXCore::CPU::WasmInternalHelper> Helpers;
    Helpers.reserve(Compilation.InternalHelpers.size());
    for (const auto& Helper : Compilation.InternalHelpers) {
      Helpers.push_back({
          Helper.Type,
          {Helper.Body.data(), Helper.Body.size()},
          std::span<const CodeEmitter::BranchHint>{Helper.BranchHints},
      });
    }

    const CodeEmitter::WasmFunctionBody Body {
        Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
    const auto Handle = Manager.CreateFunction(
        Body, BlockType, nullptr, std::span<const uint32_t>{Compilation.UsedImports},
        std::span<const FEXCore::CPU::WasmInternalHelper>{Helpers},
        std::span<const CodeEmitter::BranchHint>{Compilation.BranchHints});
    if (!Handle.Valid()) {
      Result.Error = "BatchModuleCodeManager::CreateFunction failed";
      return Result;
    }
  }

  if (Capture.ModuleBytes.empty()) {
    Result.Error = "BatchModuleCodeManager did not commit module bytes";
    return Result;
  }

  Result.CompiledRegionIndices = std::move(ActiveIndices);
  Result.WasmModuleBytes = std::move(Capture.ModuleBytes);
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegionsExternalMM(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    WasmAddressMode AddressMode,
    bool HoistFastMemHelpers,
    bool ElideStraightlineBudgetCheck,
    bool EnableMultiblock,
    bool InlineExternalTLB,
    bool Compat32,
    void (*BeforeRegion)(uint64_t EntryPC)) {
  GuestBatchCompileResult Result;
  Result.Arch = Arch;
  Result.RegionCount = static_cast<uint32_t>(Regions.size());

#if !defined(WAFEX_SNAPSHOT_COMPILER)
  (void)MemoryPages; (void)EnableTailChaining; (void)EnableDirectModuleCalls;
  (void)AddressMode; (void)HoistFastMemHelpers; (void)ElideStraightlineBudgetCheck;
  (void)EnableMultiblock; (void)InlineExternalTLB; (void)Compat32; (void)BeforeRegion;
  Result.Error = "CompileBatchRegionsExternalMM requires WAFEX_SNAPSHOT_COMPILER";
  return Result;
#else
  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  if (Regions.empty() || Regions.size() > 8) {
    Result.Error = "Batch ExternalMM region count must be 1..8";
    return Result;
  }
  if (!memory_snapshot()) {
    Result.Error = "CompileBatchRegionsExternalMM requires memory_snapshot() mode";
    return Result;
  }

  static const bool UseRelaxedFma = []() {
    const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
    return !(DisableFma && DisableFma[0] == '1');
  }();

  FEXCore::CPU::BatchModuleCodeManager::Config Runtime {};
  FEXCore::CPU::AddWasmRuntimeImports(Runtime);
  FEXCore::CPU::WasmSystemImports TemplateImports {};
  for (uint32_t i = 0; i < Runtime.FunctionImports.size(); ++i) {
    const auto& Import = Runtime.FunctionImports[i];
    const std::string_view Name {Import.Field.Buf, Import.Field.Len};
    if (Name == "WafexMemoryLoad") TemplateImports.MemoryLoad = i;
    else if (Name == "WafexMemoryStore") TemplateImports.MemoryStore = i;
    else if (Name == "WafexMemoryAtomic") TemplateImports.MemoryAtomic = i;
    else if (Name == "WafexMemoryLoadVector") TemplateImports.MemoryLoadVector = i;
    else if (Name == "WafexMemoryStoreVector") TemplateImports.MemoryStoreVector = i;
    else if (Name == "WafexMemoryCAS128") TemplateImports.MemoryCAS128 = i;
    else if (Name == "WafexMemoryBulkSet") TemplateImports.MemoryBulkSet = i;
    else if (Name == "WafexMemoryBulkCopy") TemplateImports.MemoryBulkCopy = i;
    else if (Name == "WafexSSEFloat32") TemplateImports.SSEFloat32 = i;
    else if (Name == "WafexSSEFloat64") TemplateImports.SSEFloat64 = i;
    else if (Name == "WafexSSEHalfConvert") TemplateImports.SSEHalfConvert = i;
    else if (Name == "WafexSSEFMA32") TemplateImports.SSEFMA32 = i;
    else if (Name == "WafexSSEFMA64") TemplateImports.SSEFMA64 = i;
    else if (Name == "WafexCPUID") TemplateImports.CPUID = i;
    else if (Name == "WafexXGetBV") TemplateImports.XGetBV = i;
    else if (Name == "WafexCycleCounter") TemplateImports.CycleCounter = i;
    else if (Name == "WafexProcessorID") TemplateImports.ProcessorID = i;
    else if (Name == "WafexRandom") TemplateImports.Random = i;
    else if (Name == "WafexSoftFloatBinary") TemplateImports.SoftFloatBinary = i;
    else if (Name == "WafexSoftFloatConvert") TemplateImports.SoftFloatConvert = i;
    else if (Name == "WafexSoftFloatFromInteger") TemplateImports.SoftFloatFromInteger = i;
    else if (Name == "WafexSoftFloatToInteger") TemplateImports.SoftFloatToInteger = i;
    else if (Name == "WafexSoftFloatUnary") TemplateImports.SoftFloatUnary = i;
    else if (Name == "WafexSoftFloatCompare") TemplateImports.SoftFloatCompare = i;
    else if (Name == "WafexLoadSegmentDescriptor") TemplateImports.SegmentDescriptor = i;
  }

  const bool UseMem32 = (AddressMode == WasmAddressMode::Mem32Table32);
  CodeEmitter::ModuleConfig Cfg {
      UseMem32 ? CodeEmitter::TableIndexWidth::I32 : CodeEmitter::TableIndexWidth::I64,
      UseMem32 ? CodeEmitter::MemoryAddressWidth::I32 : CodeEmitter::MemoryAddressWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  const uint64_t MinimumPages = 1;
  if (UseMem32) {
    const uint64_t MaxMem32Pages = (MemoryPages == 0 || MemoryPages > 65536u) ? 65536u : MemoryPages;
    const uint64_t MinMem32Pages = MinimumPages > MaxMem32Pages ? MaxMem32Pages : MinimumPages;
    if (!Builder.ImportSharedMemory32("env", "memory", static_cast<uint32_t>(MinMem32Pages),
                                      static_cast<uint32_t>(MaxMem32Pages))) {
      Result.Error = "Failed to define shared memory32 import";
      return Result;
    }
  } else {
    if (!Builder.ImportSharedMemory64("env", "memory", MinimumPages, MemoryPages)) {
      Result.Error = "Failed to define shared memory64 import";
      return Result;
    }
  }
  // Z2 W559: Cache BlockABIType template instead of rebuilding FunctionType vectors per region.
  static const CodeEmitter::FunctionType kBlockABIType = CodeEmitter::BlockABIType();
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(kBlockABIType);
  if (EnableTailChaining) {
    if (!Builder.TryImportTable("env", "__indirect_function_table", 0)) {
      Result.Error = "Failed to import shared table";
      return Result;
    }
  }

  const uint32_t ResolveSentinel = static_cast<uint32_t>(Runtime.FunctionImports.size());
  const uint32_t HoistSentinel = ResolveSentinel + 1u;

  FEXCore::CPU::WasmSystemImports Pass1Imports = TemplateImports;
  Pass1Imports.DirectFlatGuestMemory = false;
  Pass1Imports.UseMem32Table32 = UseMem32;
  Pass1Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Pass1Imports.EnableMultiblock = EnableMultiblock;
  Pass1Imports.NativeFloatMath = !(Arch == FEXCore::GuestArch::X86_64 && memory_snapshot());
  Pass1Imports.IsArm64Guest = (Arch == FEXCore::GuestArch::Arm64);
  Pass1Imports.IsX86Guest = (Arch == FEXCore::GuestArch::X86_64 || Arch == FEXCore::GuestArch::X86_32);
  Pass1Imports.UseRelaxedFma = UseRelaxedFma;
  Pass1Imports.OmitDirectModuleEpochCheck = false; // Mandatory epoch check on ExternalMM!
  if (HoistFastMemHelpers) {
    Pass1Imports.HoistFastMemHelpers = true;
    Pass1Imports.InlineExternalTLB = InlineExternalTLB;
    Pass1Imports.HoistFastMemImportBase = HoistSentinel;
  }
  if (EnableTailChaining) {
    Pass1Imports.TailBlockType = BlockTypeIdx;
    Pass1Imports.ResolveTailTarget = ResolveSentinel;
  }

  std::vector<GuestRegionSpec> ActiveRegions;
  std::vector<uint32_t> ActiveIndices;
  std::vector<uint32_t> ActiveDecoded;
  std::vector<uint32_t> ActiveDecodedBytes;
  std::vector<size_t> ExpectedHelperCounts;
  std::vector<uint32_t> ExpectedGlobalCounts;
  std::vector<uint32_t> UsedRuntimeImports;
  bool NeedResolveTail = false;
  bool NeedHoistFastMem = false;

  auto RecordImport = [&](uint32_t Id) {
    if (EnableTailChaining && Id == ResolveSentinel) {
      NeedResolveTail = true;
      return;
    }
    if (HoistFastMemHelpers && Id >= HoistSentinel && Id < HoistSentinel + 12u) {
      NeedHoistFastMem = true;
      // GuestMemoryOps checks MemoryLoad/MemoryStore/Vector presence before emitting hoisted FastMem calls.
      for (const auto& Fb : {TemplateImports.MemoryLoad, TemplateImports.MemoryStore,
                             TemplateImports.MemoryLoadVector, TemplateImports.MemoryStoreVector}) {
        if (Fb && *Fb < Runtime.FunctionImports.size() &&
            std::find(UsedRuntimeImports.begin(), UsedRuntimeImports.end(), *Fb) == UsedRuntimeImports.end()) {
          UsedRuntimeImports.push_back(*Fb);
        }
      }
      return;
    }
    if (Id < Runtime.FunctionImports.size() &&
        std::find(UsedRuntimeImports.begin(), UsedRuntimeImports.end(), Id) == UsedRuntimeImports.end()) {
      UsedRuntimeImports.push_back(Id);
    }
  };

  // Pass 1: discover compact imports, trimmed instruction budgets, and helper counts.
  ActiveRegions.reserve(Regions.size());
  ActiveIndices.reserve(Regions.size());
  ActiveDecoded.reserve(Regions.size());
  ActiveDecodedBytes.reserve(Regions.size());
  ExpectedHelperCounts.reserve(Regions.size());
  for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
    const auto& Region = Regions[idx];
    if (BeforeRegion) BeforeRegion(Region.EntryPC);
    uint32_t Decoded = 0;
    uint32_t DecBytes = 0;
    IRPassTelemetry Tel {};
    FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
    std::string RegionErr;
    if (!Impl_->CompileSingleRegionIR(
            Arch, Region, Pass1Imports,
            Decoded, &Tel, Pass1Comp, RegionErr,
            EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &DecBytes, Compat32) ||
        Pass1Comp.FunctionBody.empty() || Decoded == 0) {
      Result.Error = RegionErr.empty() ? "Batch ExternalMM region pass 1 failed" : std::move(RegionErr);
      return Result;
    }
    for (uint32_t Imp : Pass1Comp.UsedImports) RecordImport(Imp);
    GuestRegionSpec Clamped = Region;
    Clamped.MaxInstructions = Decoded;
    ActiveRegions.push_back(std::move(Clamped));
    ActiveIndices.push_back(idx);
    ActiveDecoded.push_back(Decoded);
    ActiveDecodedBytes.push_back(DecBytes);
    ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
    ExpectedGlobalCounts.push_back(Pass1Comp.PrivateGlobalCount);
  }

  std::sort(UsedRuntimeImports.begin(), UsedRuntimeImports.end());

  // Build compact import section with exact builder indices for IdentityMode=true in Pass 2.
  FEXCore::CPU::WasmSystemImports Pass2Imports {};
  Pass2Imports.DirectFlatGuestMemory = false;
  Pass2Imports.UseMem32Table32 = UseMem32;
  Pass2Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Pass2Imports.EnableMultiblock = EnableMultiblock;
  Pass2Imports.NativeFloatMath = Pass1Imports.NativeFloatMath;
  Pass2Imports.IsArm64Guest = Pass1Imports.IsArm64Guest;
  Pass2Imports.IsX86Guest = Pass1Imports.IsX86Guest;
  Pass2Imports.UseRelaxedFma = UseRelaxedFma;
  Pass2Imports.OmitDirectModuleEpochCheck = g_inline_leaf_omit_epoch; // H1-w306: true only for closed [Caller,Leaf,Cont]!

  uint32_t NextImport = 0;
  auto MapField = [&](const std::optional<uint32_t>& Src, std::optional<uint32_t>& Dst, uint32_t OrigIdx, uint32_t MappedIdx) {
    if (Src && *Src == OrigIdx) Dst = MappedIdx;
  };
  for (uint32_t OrigIdx : UsedRuntimeImports) {
    const auto& Import = Runtime.FunctionImports[OrigIdx];
    const auto Added = Builder.TryImportFunction(Import.Module.Buf, Import.Field.Buf, Builder.GetOrAddType(Import.Type));
    if (!Added || *Added != NextImport) {
      Result.Error = "Failed to import batch runtime helper";
      return Result;
    }
    MapField(TemplateImports.MemoryLoad, Pass2Imports.MemoryLoad, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryStore, Pass2Imports.MemoryStore, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryAtomic, Pass2Imports.MemoryAtomic, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryLoadVector, Pass2Imports.MemoryLoadVector, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryStoreVector, Pass2Imports.MemoryStoreVector, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryCAS128, Pass2Imports.MemoryCAS128, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryBulkSet, Pass2Imports.MemoryBulkSet, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryBulkCopy, Pass2Imports.MemoryBulkCopy, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFloat32, Pass2Imports.SSEFloat32, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFloat64, Pass2Imports.SSEFloat64, OrigIdx, NextImport);
    MapField(TemplateImports.SSEHalfConvert, Pass2Imports.SSEHalfConvert, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFMA32, Pass2Imports.SSEFMA32, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFMA64, Pass2Imports.SSEFMA64, OrigIdx, NextImport);
    MapField(TemplateImports.CPUID, Pass2Imports.CPUID, OrigIdx, NextImport);
    MapField(TemplateImports.XGetBV, Pass2Imports.XGetBV, OrigIdx, NextImport);
    MapField(TemplateImports.CycleCounter, Pass2Imports.CycleCounter, OrigIdx, NextImport);
    MapField(TemplateImports.ProcessorID, Pass2Imports.ProcessorID, OrigIdx, NextImport);
    MapField(TemplateImports.Random, Pass2Imports.Random, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatBinary, Pass2Imports.SoftFloatBinary, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatConvert, Pass2Imports.SoftFloatConvert, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatFromInteger, Pass2Imports.SoftFloatFromInteger, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatToInteger, Pass2Imports.SoftFloatToInteger, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatUnary, Pass2Imports.SoftFloatUnary, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatCompare, Pass2Imports.SoftFloatCompare, OrigIdx, NextImport);
    MapField(TemplateImports.SegmentDescriptor, Pass2Imports.SegmentDescriptor, OrigIdx, NextImport);
    ++NextImport;
  }
  if (EnableTailChaining && NeedResolveTail) {
    const auto Added = Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx);
    if (!Added || *Added != NextImport) {
      Result.Error = "Failed to import batch WafexResolveTailTarget";
      return Result;
    }
    Pass2Imports.TailBlockType = BlockTypeIdx;
    Pass2Imports.ResolveTailTarget = NextImport++;
    Pass2Imports.EnablePrivateGlobalMIC = true;
  }
  if (HoistFastMemHelpers && NeedHoistFastMem) {
    static constexpr const char* kHoistableFastMemNames[12] = {
      "WafexFastMemLoad8", "WafexFastMemLoad16", "WafexFastMemLoad32", "WafexFastMemLoad64",
      "WafexFastMemLoad128", "WafexFastMemStore8", "WafexFastMemStore16", "WafexFastMemStore32",
      "WafexFastMemStore64", "WafexFastMemStore128", "WafexFastMemProbeReadSpan", "WafexFastMemProbeWriteSpan",
    };
    auto MakeHoistableFastMemType = [](uint32_t Slot) -> CodeEmitter::FunctionType {
      using VT = CodeEmitter::ValType;
      if (Slot <= 3u) return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64, VT::I32}};
      if (Slot == 4u) return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::V128, VT::I32}};
      if (Slot <= 8u) return {{VT::I64, VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      if (Slot == 9u) return {{VT::I64, VT::V128, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    };
    const uint32_t HoistBase = NextImport;
    for (uint32_t Slot = 0; Slot < 12u; ++Slot) {
      const uint32_t TypeIdx = Builder.GetOrAddType(MakeHoistableFastMemType(Slot));
      const auto Added = Builder.TryImportFunction("env", kHoistableFastMemNames[Slot], TypeIdx);
      if (!Added || *Added != NextImport) {
        Result.Error = "Failed to import batch hoisted FastMem helper";
        return Result;
      }
      ++NextImport;
    }
    Pass2Imports.HoistFastMemHelpers = true;
    Pass2Imports.InlineExternalTLB = InlineExternalTLB;
    Pass2Imports.HoistFastMemImportBase = HoistBase;
  }

  const uint32_t NumImports = NextImport;
  Result.ImportCount = NumImports;
  Result.FirstRegionFuncIndex = NumImports;

  std::vector<FEXCore::CPU::Wasm64IRCompileResult> FinalCompilations;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;

  // Pass 2 (converges in <= 2 attempts if DirectModuleReturnTargets changes TailProbeHelper count).
  bool Converged = false;
  for (int Attempt = 0; Attempt < 2 && !Converged; ++Attempt) {
    DirectTargets.clear();
    DirectReturnTargets.clear();
    uint32_t NextIdx = NumImports;
    for (size_t i = 0; i < ActiveRegions.size(); ++i) {
      if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
        DirectTargets.push_back({ActiveRegions[i].EntryPC, NextIdx});
        if (ActiveRegions[i].IsReturnTarget) {
          DirectReturnTargets.push_back({ActiveRegions[i].EntryPC, NextIdx});
        }
      }
      NextIdx += 1u + static_cast<uint32_t>(ExpectedHelperCounts[i]);
    }
    if (NextIdx >= 128u) {
      Result.Error = "Batch module function index exceeds 1-byte ULEB128 limit (128)";
      return Result;
    }
    std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
              [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });

    FinalCompilations.clear();
    FinalCompilations.reserve(ActiveRegions.size());
    bool HelperCountsMatch = true;
    uint32_t CurIdx = NumImports;
    uint32_t CurGlobalIdx = 0;
    for (size_t i = 0; i < ActiveRegions.size(); ++i) {
      const auto& Region = ActiveRegions[i];
      if (BeforeRegion) BeforeRegion(Region.EntryPC);
      FEXCore::CPU::WasmSystemImports RegionImports = Pass2Imports;
      RegionImports.DirectFunctionBaseIndex = CurIdx;
      RegionImports.PrivateGlobalBase = CurGlobalIdx;
      std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredReturnTargets;
      std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredIndirectTargets;
      if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
        RegionImports.DirectModuleTargets = DirectTargets;
        RegionImports.DirectModuleReturnTargets = DirectReturnTargets;
        if (!Region.AllowedReturnTargets.empty()) {
          for (const auto& T : DirectReturnTargets) {
            if (std::find(Region.AllowedReturnTargets.begin(), Region.AllowedReturnTargets.end(), T.GuestRIP) !=
                Region.AllowedReturnTargets.end()) {
              FilteredReturnTargets.push_back(T);
            }
          }
          RegionImports.DirectModuleReturnTargets = FilteredReturnTargets;
        }
        if (!Region.AllowedIndirectTargets.empty()) {
          for (const auto& T : DirectTargets) {
            if (std::find(Region.AllowedIndirectTargets.begin(), Region.AllowedIndirectTargets.end(), T.GuestRIP) !=
                Region.AllowedIndirectTargets.end()) {
              FilteredIndirectTargets.push_back(T);
              if (FilteredIndirectTargets.size() >= 4) break;
            }
          }
          std::sort(FilteredIndirectTargets.begin(), FilteredIndirectTargets.end(),
                    [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
          RegionImports.DirectModuleIndirectTargets = FilteredIndirectTargets;
        }
      }

      uint32_t Decoded = 0;
      uint32_t DecBytes = 0;
      IRPassTelemetry Tel {};
      FEXCore::CPU::Wasm64IRCompileResult Comp;
      if (!Impl_->CompileSingleRegionIR(
              Arch, Region, RegionImports,
              Decoded, &Tel, Comp, Result.Error,
              EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &DecBytes, Compat32) ||
          Comp.FunctionBody.empty()) {
        if (Result.Error.empty()) Result.Error = "Batch ExternalMM pass 2 failed";
        return Result;
      }
      if (Comp.InternalHelpers.size() != ExpectedHelperCounts[i]) {
        ExpectedHelperCounts[i] = Comp.InternalHelpers.size();
        HelperCountsMatch = false;
      }
      if (Comp.PrivateGlobalCount != ExpectedGlobalCounts[i]) {
        ExpectedGlobalCounts[i] = Comp.PrivateGlobalCount;
        HelperCountsMatch = false;
      }
      ActiveDecoded[i] = Decoded;
      ActiveDecodedBytes[i] = DecBytes;
      CurIdx += 1u + static_cast<uint32_t>(Comp.InternalHelpers.size());
      CurGlobalIdx += Comp.PrivateGlobalCount;
      FinalCompilations.push_back(std::move(Comp));
    }
    Converged = HelperCountsMatch;
  }

  if (!Converged) {
    Result.Error = "Batch ExternalMM helper counts did not converge";
    return Result;
  }

  // Emit all region functions, private MIC globals, and internal helpers in exact index order.
  uint32_t TotalBatchGlobals = 0;
  for (size_t i = 0; i < ActiveRegions.size(); ++i) {
    const auto& Comp = FinalCompilations[i];
    TotalBatchGlobals += Comp.PrivateGlobalCount;
    const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
    char NameBuf[16];
    std::snprintf(NameBuf, sizeof(NameBuf), "b%zu", i);
    if (!Builder.ExportFunction(FuncIdx, CodeEmitter::WasmName {NameBuf})) {
      Result.Error = "Failed to export batch region function";
      return Result;
    }
    const CodeEmitter::WasmFunctionBody Body {Comp.FunctionBody.data(), Comp.FunctionBody.size()};
    if (!Builder.SetCodeBody(FuncIdx, Body)) {
      Result.Error = "Failed to set batch region function body";
      return Result;
    }
    if (!Comp.BranchHints.empty()) {
      (void)Builder.SetBranchHints(FuncIdx, Comp.BranchHints);
    }
    for (const auto& Helper : Comp.InternalHelpers) {
      const uint32_t HelperTypeIdx = Builder.GetOrAddType(Helper.Type);
      const uint32_t HelperIdx = Builder.AddFunction(HelperTypeIdx);
      const CodeEmitter::WasmFunctionBody HelperBody {Helper.Body.data(), Helper.Body.size()};
      if (!Builder.SetCodeBody(HelperIdx, HelperBody)) {
        Result.Error = "Failed to set batch internal helper body";
        return Result;
      }
      if (!Helper.BranchHints.empty()) {
        (void)Builder.SetBranchHints(HelperIdx, Helper.BranchHints);
      }
    }
  }

  // C3-w114: Match single-region cold sentinel (UINT64_C(0x100000000), low-32 == 0).
  if (TotalBatchGlobals == 0u) {
    const auto ModuleVec = Builder.Finalize();
    Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  } else {
    thread_local std::vector<CodeEmitter::ModuleBuilder::GlobalDef> BatchGlobals;
    BatchGlobals.assign(
        TotalBatchGlobals, {CodeEmitter::ValType::I64, UINT64_C(0x100000000)});
    const auto ModuleVec = Builder.FinalizeWithGlobals(BatchGlobals);
    Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  }
  Result.RegionCount = static_cast<uint32_t>(ActiveRegions.size());
  Result.CompiledRegionIndices = std::move(ActiveIndices);
  Result.DecodedInstructions = std::move(ActiveDecoded);
  Result.DecodedBytes = std::move(ActiveDecodedBytes);
  Result.DirectTargetCount = static_cast<uint32_t>(DirectTargets.size());
  Result.DirectReturnTargetCount = static_cast<uint32_t>(DirectReturnTargets.size());
  Result.Success = true;
  return Result;
#endif
}

} // namespace Wafex::GuestIR
