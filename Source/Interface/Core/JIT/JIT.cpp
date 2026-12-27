// SPDX-License-Identifier: MIT
#include "JITClass.h"
#include "Interface/Core/Backend.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Interface/IR/WasmPasses.h"
#include "Interface/Core/TailCache.h"

#include "Interface/Core/CodeManager.h"
#include "Interface/Core/GuestPreIRCache.h"
#include "Interface/Core/Runtime/PersistentBlockCache.h"
#include "Interface/Core/JIT/Relocations.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Context/Context.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {
  struct WafexJitStageProfile {
    std::atomic<uint64_t> CacheLookupNs {0};
    std::atomic<uint64_t> WasmLowerNs {0};
    std::atomic<uint64_t> ArenaFlushNs {0};
    std::atomic<uint64_t> TotalBlocks {0};
    std::atomic<uint64_t> CacheHits {0};
    std::atomic<uint64_t> CacheMisses {0};
    std::atomic<uint64_t> CacheStores {0};
    std::atomic<uint64_t> SkipHelpers {0};
    std::atomic<uint64_t> SkipCap {0};
    static constexpr size_t MaxTrackedSkipOps = 512;
    std::atomic<uint64_t> SkipOpCounts[MaxTrackedSkipOps] {};
    std::atomic<bool> Dumped {false};
  };

  bool ProfileJitStagesEnabled() noexcept {
    static const bool Enabled = []() {
      const char* V = std::getenv("WAFEX_PROFILE_JIT_STAGES");
      return V && V[0] == '1' && V[1] == '\0';
    }();
    return Enabled;
  }

  WafexJitStageProfile& GetJitStageProfile() noexcept {
    static WafexJitStageProfile Profile;
    return Profile;
  }

  inline uint64_t JitStageNowNs() noexcept {
    return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }
} // namespace

extern "C" void WafexDumpJitStageProfileOnce() noexcept {
  if (!ProfileJitStagesEnabled()) {
    return;
  }
  auto& P = GetJitStageProfile();
  if (P.Dumped.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  char Buf[512];
  int Len = std::snprintf(
    Buf, sizeof(Buf),
    "[wafex-jit-profile] blocks=%llu lookup=%.2fms lower=%.2fms flush=%.2fms "
    "hits=%llu misses=%llu stores=%llu skip_helpers=%llu skip_cap=%llu",
    static_cast<unsigned long long>(P.TotalBlocks.load(std::memory_order_relaxed)),
    double(P.CacheLookupNs.load(std::memory_order_relaxed)) / 1e6,
    double(P.WasmLowerNs.load(std::memory_order_relaxed)) / 1e6,
    double(P.ArenaFlushNs.load(std::memory_order_relaxed)) / 1e6,
    static_cast<unsigned long long>(P.CacheHits.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(P.CacheMisses.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(P.CacheStores.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(P.SkipHelpers.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(P.SkipCap.load(std::memory_order_relaxed)));
  if (Len > 0 && static_cast<size_t>(Len) < sizeof(Buf) - 1) {
    struct SkipEntry { uint32_t Op; uint64_t Count; };
    SkipEntry Top[5] {};
    size_t TopCount = 0;
    for (uint32_t Op = 0; Op < WafexJitStageProfile::MaxTrackedSkipOps; ++Op) {
      const uint64_t C = P.SkipOpCounts[Op].load(std::memory_order_relaxed);
      if (C == 0) {
        continue;
      }
      if (TopCount < 5 || C > Top[TopCount - 1].Count) {
        size_t Pos = TopCount < 5 ? TopCount++ : 4;
        while (Pos > 0 && C > Top[Pos - 1].Count) {
          Top[Pos] = Top[Pos - 1];
          --Pos;
        }
        Top[Pos] = {Op, C};
      }
    }
    if (TopCount > 0) {
      int Added = std::snprintf(Buf + Len, sizeof(Buf) - static_cast<size_t>(Len), " top_skip_ops=");
      if (Added > 0) {
        Len += Added;
      }
      for (size_t I = 0; I < TopCount && static_cast<size_t>(Len) < sizeof(Buf) - 2; ++I) {
        const auto Name = IR::GetName(static_cast<IR::IROps>(Top[I].Op));
        Added = std::snprintf(Buf + Len, sizeof(Buf) - static_cast<size_t>(Len),
                              "%s%.*s:%llu",
                              I == 0 ? "" : ",",
                              static_cast<int>(Name.size()), Name.data(),
                              static_cast<unsigned long long>(Top[I].Count));
        if (Added > 0) {
          Len += Added;
        }
      }
    }
    if (static_cast<size_t>(Len) < sizeof(Buf) - 1) {
      Buf[Len++] = '\n';
    }
    const size_t N = static_cast<size_t>(Len) < sizeof(Buf) ? static_cast<size_t>(Len) : sizeof(Buf) - 1;
    (void)::write(STDERR_FILENO, Buf, N);
  }
}
Wasm64JITCore::Wasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager)
  : CPUBackend(*Context, Thread)
  , Manager(&CodeManager) {
  LOGMAN_THROW_A_FMT(Context != nullptr && Thread != nullptr && static_cast<bool>(Thread->PassManager),
                     "Wasm64 JIT requires a valid context, thread, and pass manager");
  Wasm64::ConfigureWasmPasses(*Thread->PassManager);
}

Wasm64JITCore::~Wasm64JITCore() {
  WafexDumpJitStageProfileOnce();
  if (!SlotToHandle.empty()) {
    ClearCache();
  }
}

CPUBackend::CompiledCode Wasm64JITCore::EmitJITCode(uint64_t Entry, uint64_t Size, bool SingleInst, const FEXCore::IR::IRListView* IR,
                                                    FEXCore::Core::DebugData* DebugData, bool CheckTF) {
  (void)Size;
  (void)SingleInst;
  (void)DebugData;

  if (IR == nullptr || ThreadState == nullptr || ThreadState->CTX == nullptr) {
    ERROR_AND_DIE_FMT("Wasm64 JIT requires a valid IR list and thread context");
  }
  if (!ImportsCached) {
    CachedSystemImports = WasmSystemImports {
      .MemoryLoad = Manager->FindFunctionImport("env", "WafexMemoryLoad"),
      .MemoryStore = Manager->FindFunctionImport("env", "WafexMemoryStore"),
      .MemoryLoadVector = Manager->FindFunctionImport("env", "WafexMemoryLoadVector"),
      .MemoryStoreVector = Manager->FindFunctionImport("env", "WafexMemoryStoreVector"),
      .MemoryAtomic = Manager->FindFunctionImport("env", "WafexMemoryAtomic"),
      .MemoryCAS128 = Manager->FindFunctionImport("env", "WafexMemoryCAS128"),
      .MemoryBulkSet = Manager->FindFunctionImport("env", "WafexMemoryBulkSet"),
      .MemoryBulkCopy = Manager->FindFunctionImport("env", "WafexMemoryBulkCopy"),
      .ValidateCodeBytes = Manager->FindFunctionImport("env", "WafexValidateCodeBytes"),
      .CPUID = Manager->FindFunctionImport("env", "WafexCPUID"),
      .XGetBV = Manager->FindFunctionImport("env", "WafexXGetBV"),
      .CycleCounter = Manager->FindFunctionImport("env", "WafexCycleCounter"),
      .ProcessorID = Manager->FindFunctionImport("env", "WafexProcessorID"),
      .SegmentDescriptor = Manager->FindFunctionImport("env", "WafexLoadSegmentDescriptor"),
      .TelemetrySetValue = Manager->FindFunctionImport("env", "WafexTelemetrySetValue"),
      .Random = Manager->FindFunctionImport("env", "WafexRandom"),
      .InvalidateCode = Manager->FindFunctionImport("env", "WafexInvalidateCode"),
      .SoftFloatBinary = Manager->FindFunctionImport("env", "WafexSoftFloatBinary"),
      .SoftFloatConvert = Manager->FindFunctionImport("env", "WafexSoftFloatConvert"),
      .SoftFloatFromInteger = Manager->FindFunctionImport("env", "WafexSoftFloatFromInteger"),
      .SoftFloatToInteger = Manager->FindFunctionImport("env", "WafexSoftFloatToInteger"),
      .SoftFloatUnary = Manager->FindFunctionImport("env", "WafexSoftFloatUnary"),
      .SoftFloatCompare = Manager->FindFunctionImport("env", "WafexSoftFloatCompare"),
      .SSEFloat32 = Manager->FindFunctionImport("env", "WafexSSEFloat32"),
      .SSEFloat64 = Manager->FindFunctionImport("env", "WafexSSEFloat64"),
      .SSEFMA32 = Manager->FindFunctionImport("env", "WafexSSEFMA32"),
      .SSEFMA64 = Manager->FindFunctionImport("env", "WafexSSEFMA64"),
      .SSEHalfConvert = Manager->FindFunctionImport("env", "WafexSSEHalfConvert"),
      .ResolveTailTarget = Manager->FindFunctionImport("env", "WafexResolveTailTarget"),
      .FastSyscall = Manager->FindFunctionImport("env", "WafexFastSyscall"),
      .RawSyscall0 = Manager->FindFunctionImport("env", "WafexRawSyscall0"),
      .RawSyscall3 = Manager->FindFunctionImport("env", "WafexRawSyscall3"),
      .RawSyscallFlags = Manager->FindFunctionImport("env", "WafexRawSyscallFlags"),
      .TailBlockType = Manager->TailBlockTypeIndex(),
    };
    CachedThunkImport = Manager->FindFunctionImport("env", "WafexThunk");
    ImportsCached = true;
  }
  LastExtraCodePages.clear();
  const auto* GuestContext = static_cast<const Context::ContextImpl*>(ThreadState->CTX);
  const auto GuestArch = static_cast<FEXCore::GuestArch>(ThreadState->CurrentFrame->State.GuestExt.GuestArchTag);
  const bool IsNonX86Guest =
    GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::Arm32 ||
    GuestArch == FEXCore::GuestArch::RiscV64 || GuestArch == FEXCore::GuestArch::RiscV32;
  const bool EffectiveIs64BitMode =
    IsNonX86Guest ? (GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::RiscV64)
                  : FEX::HLE::WafexIs64BitCodeSegment(ThreadState->CurrentFrame, GuestContext->Config.Is64BitMode);
  const auto GuestAddressSize = EffectiveIs64BitMode ? IR::OpSize::i64Bit : IR::OpSize::i32Bit;
  WasmSystemImports EffectiveImports = CachedSystemImports;
  if (IsNonX86Guest) {
    EffectiveImports.NativeFloatMath = true;
  }
  {
    static const bool UseRelaxedFma = []() {
      const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
      return !(DisableFma && DisableFma[0] == '1');
    }();
    EffectiveImports.UseRelaxedFma = UseRelaxedFma;
  }
  EffectiveImports.IsArm64Guest = (GuestArch == FEXCore::GuestArch::Arm64);
  EffectiveImports.IsX86Guest = !IsNonX86Guest;
  const WasmReadOnlyMemoryReader ReadOnlyReader {
    .Read = [](void* Ud, uint64_t Addr, void* Dst, size_t Len) noexcept {
      return Wasm64ReadGuestReadOnlyData(static_cast<FEXCore::Core::InternalThreadState*>(Ud), Addr, Dst, Len);
    },
    .TranslatePage = [](void* Ud, uint64_t GuestPage, uint64_t* HostPageOut) noexcept {
      return Wasm64TranslateGuestReadOnlyPage(static_cast<FEXCore::Core::InternalThreadState*>(Ud), GuestPage, HostPageOut);
    },
    .UserData = ThreadState,
  };
  auto& BlockCache = PersistentBlockCache::Default();
  const bool IsRelocatableSingleBlock =
    EffectiveImports.DirectModuleTargets.empty() &&
    EffectiveImports.DirectModuleReturnTargets.empty() &&
    EffectiveImports.DirectModuleIndirectTargets.empty();
  bool UseBlockCache = BlockCache.Enabled() && IsRelocatableSingleBlock;
  if (!UseBlockCache) {
    EffectiveImports.DirectFunctionBaseIndex = Manager->NextDefinedFunctionIndex();
  }
  // TranslatePage bakes a process-local host mmap address into Wasm64 memarg.offset
  // (MemoryOps.cpp), which segfaults or reads wrong data on cross-process cache replay
  // (PersistentBlockCache AND WAFEX_CODE_ARENA GuestPreIRCache) even with ASLR disabled.
  // Read bakes live RO jump-table targets into BlockDirectJumpTables (IRCompiler.cpp:12286)
  // without hashing table contents into PersistentBlockCache's key, so disable it too.
  WasmReadOnlyMemoryReader EffectiveReadOnlyReader = ReadOnlyReader;
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  constexpr bool CrossProcessPreIRCache = true;
#else
  constexpr bool CrossProcessPreIRCache = false;
#endif
  if (UseBlockCache || CrossProcessPreIRCache) {
    EffectiveReadOnlyReader.Read = nullptr;
    EffectiveReadOnlyReader.TranslatePage = nullptr;
  }
  uint64_t CacheKeyHi = 0;
  uint64_t CacheKeyLo = 0;
  Wasm64IRCompileResult Compilation {};
  bool CacheHit = false;
  if (UseBlockCache) {
    auto MixU64 = [](uint64_t H, uint64_t V) noexcept {
      H ^= V + 0x9E3779B97F4A7C15ULL + (H << 6) + (H >> 2);
      H ^= H >> 30;
      H *= 0xBF58476D1CE4E5B9ULL;
      H ^= H >> 27;
      H *= 0x94D049BB133111EBULL;
      return H ^ (H >> 31);
    };
    constexpr auto HashCString = [](const char* S, uint64_t Seed) noexcept -> uint64_t {
      uint64_t H = Seed;
      for (; *S != '\0'; ++S) {
        H ^= static_cast<uint8_t>(*S);
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr uint64_t JitAbiVersion = kWafexJitAbiVersion;
    constexpr uint64_t JitFingerprint =
      HashCString(__TIME__, HashCString(__DATE__, 0xCBF29CE484222325ULL ^ JitAbiVersion));
    const uint64_t OptionFlags =
      (CheckTF ? 1ULL : 0ULL) |
      (EffectiveImports.DirectFlatGuestMemory ? 2ULL : 0ULL) |
      (EffectiveImports.NativeFloatMath ? 4ULL : 0ULL) |
      (EffectiveImports.UseRelaxedFma ? 8ULL : 0ULL) |
      (EffectiveImports.IsArm64Guest ? 16ULL : 0ULL) |
      (static_cast<uint64_t>(GuestAddressSize) << 8);
    CacheKeyHi = MixU64(MixU64(JitFingerprint, Entry), OptionFlags);
    CacheKeyLo = MixU64(0x84222325CBF29CE4ULL ^ JitAbiVersion, static_cast<uint64_t>(GuestArch));
    for (auto [BlockNode, BlockHeader] : IR->GetBlocks()) {
      (void)BlockHeader;
      CacheKeyHi = MixU64(CacheKeyHi, 0xB10C0001ULL);
      for (auto [Node, Header] : IR->GetCode(BlockNode)) {
        // Hash strictly canonical fields (never raw struct padding or host pointers).
        const uint8_t NumArgs = IR::GetArgs(Header->Op);
        CacheKeyHi = MixU64(CacheKeyHi,
                            (static_cast<uint64_t>(Header->Op) << 32) |
                            (static_cast<uint64_t>(Header->Size) << 16) |
                            (static_cast<uint64_t>(Header->ElementSize) << 8) |
                            static_cast<uint64_t>(NumArgs));
        CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(Node->Reg));
        for (uint8_t A = 0; A < NumArgs; ++A) {
          CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(Header->Args[A].ID().Value));
        }
        const size_t BaseBytes = sizeof(IR::IROp_Header) + size_t{NumArgs} * sizeof(IR::OrderedNodeWrapper);
        const size_t TotalBytes = IR::GetSize(Header->Op);
        if (TotalBytes > BaseBytes) {
          switch (Header->Op) {
          case IR::OP_CONSTANT: {
            const auto* Op = IR->GetOp<IR::IROp_Constant>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(Op->Constant));
            // Pad is semantic enum IR::ConstPad (NoPad/etc.), not struct padding.
            CacheKeyHi = MixU64(CacheKeyHi, (uint64_t{static_cast<uint32_t>(Op->MaxBytes)} << 8) | static_cast<uint64_t>(Op->Pad));
            break;
          }
          case IR::OP_INLINECONSTANT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_InlineConstant>(Node)->Constant);
            break;
          case IR::OP_LOADCONTEXT: {
            const auto* Op = IR->GetOp<IR::IROp_LoadContext>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_STORECONTEXT: {
            const auto* Op = IR->GetOp<IR::IROp_StoreContext>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_CONDJUMP: {
            const auto* Op = IR->GetOp<IR::IROp_CondJump>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Cond) << 16) |
                                (static_cast<uint64_t>(Op->CompareSize) << 8) |
                                (Op->FromNZCV ? 1ULL : 0ULL));
            CacheKeyHi = MixU64(CacheKeyHi, (uint64_t{Op->TrueBlock.ID().Value} << 32) | uint64_t{Op->FalseBlock.ID().Value});
            break;
          }
          case IR::OP_EXITFUNCTION: {
            const auto* Op = IR->GetOp<IR::IROp_ExitFunction>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(Op->Hint));
            // PatchSiteAddress is a guest address (never a host pointer).
            CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(Op->PatchSiteAddress));
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(Op->PatchSiteSize));
            break;
          }
          case IR::OP_GUESTOPCODE: {
            const auto* Op = IR->GetOp<IR::IROp_GuestOpcode>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, Op->GuestEntryOffset);
            break;
          }
          case IR::OP_INVALIDATEFLAGS: {
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_InvalidateFlags>(Node)->Flags);
            break;
          }
          case IR::OP_ENTRYPOINTOFFSET: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_EntrypointOffset>(Node)->Offset));
            break;
          }
          case IR::OP_INLINEENTRYPOINTOFFSET: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_InlineEntrypointOffset>(Node)->Offset));
            break;
          }
          case IR::OP_VALIDATECODEBYTES: {
            const auto* Op = IR->GetOp<IR::IROp_ValidateCodeBytes>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, Op->ExpectedLow);
            CacheKeyHi = MixU64(CacheKeyHi, Op->ExpectedHigh);
            CacheKeyLo = MixU64(CacheKeyLo, Op->CodeLength);
            break;
          }
          case IR::OP_WASMSYSCALL: {
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmSyscall>(Node)->IsSyscallInst ? 1ULL : 0ULL);
            break;
          }
          case IR::OP_BREAK: {
            const auto& R = IR->GetOp<IR::IROp_Break>(Node)->Reason;
            CacheKeyLo = MixU64(CacheKeyLo,
                                (uint64_t{R.ErrorRegister} << 32) |
                                (uint64_t{R.Signal} << 24) |
                                (uint64_t{R.TrapNumber} << 16) |
                                (uint64_t{R.si_code} << 8) |
                                (R.HasFaultAddress ? 1ULL : 0ULL));
            if (R.HasFaultAddress) {
              CacheKeyHi = MixU64(CacheKeyHi, R.FaultAddress);
            }
            break;
          }
          case IR::OP_LOADREGISTER: {
            const auto* Op = IR->GetOp<IR::IROp_LoadRegister>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Reg} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_SPILLREGISTER: {
            const auto* Op = IR->GetOp<IR::IROp_SpillRegister>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Slot} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_FILLREGISTER: {
            const auto* Op = IR->GetOp<IR::IROp_FillRegister>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Slot} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_LOADCONTEXTPAIR: {
            const auto* Op = IR->GetOp<IR::IROp_LoadContextPair>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_STORECONTEXTPAIR: {
            const auto* Op = IR->GetOp<IR::IROp_StoreContextPair>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_LOADCONTEXTINDEXED: {
            const auto* Op = IR->GetOp<IR::IROp_LoadContextIndexed>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->BaseOffset} << 32) | uint64_t{Op->Stride});
            CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_STORECONTEXTINDEXED: {
            const auto* Op = IR->GetOp<IR::IROp_StoreContextIndexed>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->BaseOffset} << 32) | uint64_t{Op->Stride});
            CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_FORMCONTEXTADDRESS: {
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_FormContextAddress>(Node)->Stride);
            break;
          }
          case IR::OP_LOADMEM: {
            const auto* Op = IR->GetOp<IR::IROp_LoadMem>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_STOREMEM: {
            const auto* Op = IR->GetOp<IR::IROp_StoreMem>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_LOADMEMTSO: {
            const auto* Op = IR->GetOp<IR::IROp_LoadMemTSO>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_STOREMEMTSO: {
            const auto* Op = IR->GetOp<IR::IROp_StoreMemTSO>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_WASMLOADMEMTSO: {
            const auto* Op = IR->GetOp<IR::IROp_WasmLoadMemTSO>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_LOADMEMPAIR: {
            const auto* Op = IR->GetOp<IR::IROp_LoadMemPair>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_STOREMEMPAIR: {
            const auto* Op = IR->GetOp<IR::IROp_StoreMemPair>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 8) | static_cast<uint64_t>(Op->Class));
            break;
          }
          case IR::OP_NZCVSELECT: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_NZCVSelect>(Node)->Cond));
            break;
          }
          case IR::OP_SELECT: {
            const auto* Op = IR->GetOp<IR::IROp_Select>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->CompareSize) << 8) | static_cast<uint64_t>(Op->Cond));
            break;
          }
          case IR::OP_NEG: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Neg>(Node)->Cond));
            break;
          }
          case IR::OP_BFE: {
            const auto* Op = IR->GetOp<IR::IROp_Bfe>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Width} << 8) | uint64_t{Op->lsb});
            break;
          }
          case IR::OP_BFI: {
            const auto* Op = IR->GetOp<IR::IROp_Bfi>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Width} << 8) | uint64_t{Op->lsb});
            break;
          }
          case IR::OP_ADDSHIFT: {
            const auto* Op = IR->GetOp<IR::IROp_AddShift>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Shift) << 8) | uint64_t{Op->ShiftAmount});
            break;
          }
          case IR::OP_SUBSHIFT: {
            const auto* Op = IR->GetOp<IR::IROp_SubShift>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Shift) << 8) | uint64_t{Op->ShiftAmount});
            break;
          }
          case IR::OP_ANDSHIFT: {
            const auto* Op = IR->GetOp<IR::IROp_AndShift>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Shift) << 8) | uint64_t{Op->ShiftAmount});
            break;
          }
          case IR::OP_XORSHIFT: {
            const auto* Op = IR->GetOp<IR::IROp_XorShift>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Shift) << 8) | uint64_t{Op->ShiftAmount});
            break;
          }
          case IR::OP_MEMSET: {
            const auto* Op = IR->GetOp<IR::IROp_MemSet>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Size) << 1) | (Op->IsAtomic ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_MEMCPY: {
            const auto* Op = IR->GetOp<IR::IROp_MemCpy>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Size) << 1) | (Op->IsAtomic ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VLOADNONTEMPORAL: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(static_cast<int64_t>(IR->GetOp<IR::IROp_VLoadNonTemporal>(Node)->Offset)));
            break;
          }
          case IR::OP_VSTORENONTEMPORAL: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(static_cast<int64_t>(IR->GetOp<IR::IROp_VStoreNonTemporal>(Node)->Offset)));
            break;
          }
          case IR::OP_VSTORENONTEMPORALPAIR: {
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(static_cast<int64_t>(IR->GetOp<IR::IROp_VStoreNonTemporalPair>(Node)->Offset)));
            break;
          }
          case IR::OP_WASMADDRSCALEADD: {
            const auto* Op = IR->GetOp<IR::IROp_WasmAddrScaleAdd>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{static_cast<uint32_t>(Op->Disp)} << 8) | uint64_t{Op->Shift});
            break;
          }
          case IR::OP_WASMBITFIELDANDSHIFT: {
            const auto* Op = IR->GetOp<IR::IROp_WasmBitfieldAndShift>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, Op->Mask);
            CacheKeyHi = MixU64(CacheKeyHi, Op->Shift);
            break;
          }
          case IR::OP_WASMROTXOR: {
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmRotXor>(Node)->Rot);
            break;
          }
          case IR::OP_WASMMASKALU: {
            const auto* Op = IR->GetOp<IR::IROp_WasmMaskALU>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, Op->Mask);
            CacheKeyHi = MixU64(CacheKeyHi, Op->ALUOp);
            break;
          }
          case IR::OP_WASMSHIFTALU: {
            const auto* Op = IR->GetOp<IR::IROp_WasmShiftALU>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->ShiftKind} << 16) | (uint64_t{Op->ShiftAmt} << 8) | uint64_t{Op->AluOp});
            break;
          }
          case IR::OP_WASMEXTENDALU: {
            const auto* Op = IR->GetOp<IR::IROp_WasmExtendALU>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->ExtKind} << 16) | (uint64_t{Op->ShiftAmt} << 8) | uint64_t{Op->AluOp});
            break;
          }
          case IR::OP_WASMMINMAX: {
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmMinMax>(Node)->Kind);
            break;
          }
          case IR::OP_WASMTHREEWAYCMP: {
            const auto* Op = IR->GetOp<IR::IROp_WasmThreeWayCmp>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->CompareSize) << 1) | (Op->Signed ? 1ULL : 0ULL));
            break;
          }
          // High-frequency x86_64 / SSE / Wasm fused ops (unlocks ~95%+ PersistentBlockCache coverage).
          case IR::OP_ALLOCATEGPR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_AllocateGPR>(Node)->ForPair ? 1ULL : 0ULL);
            break;
          case IR::OP_WASMLOADMEM: {
            const auto* Op = IR->GetOp<IR::IROp_WasmLoadMem>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Class) << 24) |
                                (static_cast<uint64_t>(Op->Align) << 16) |
                                (static_cast<uint64_t>(Op->OffsetType) << 8) |
                                uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_WASMCHECKALIGNMENT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmCheckAlignment>(Node)->Alignment);
            break;
          case IR::OP_WASMMADD:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmMAdd>(Node)->Subtract ? 1ULL : 0ULL);
            break;
          case IR::OP_WASMFLOATMULADD:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmFloatMulAdd>(Node)->Subtract ? 1ULL : 0ULL);
            break;
          case IR::OP_WASMVECTORFLOATMULADD:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmVectorFloatMulAdd>(Node)->Subtract ? 1ULL : 0ULL);
            break;
          case IR::OP_WASMVEXTRACTTOGPR: {
            const auto* Op = IR->GetOp<IR::IROp_WasmVExtractToGPR>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->VectorSize) << 8) | uint64_t{Op->Index});
            break;
          }
          case IR::OP_WASMVLOADVECTORELEMENT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_WasmVLoadVectorElement>(Node)->Index);
            break;
          case IR::OP_WASMVLOADCONTEXTELEMENT: {
            const auto* Op = IR->GetOp<IR::IROp_WasmVLoadContextElement>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Stride} << 8) | uint64_t{Op->Lane});
            break;
          }
          case IR::OP_WASMVLOADNONTEMPORAL: {
            const auto* Op = IR->GetOp<IR::IROp_WasmVLoadNonTemporal>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{static_cast<uint8_t>(Op->Offset)} << 8) | uint64_t{Op->RequiredAlignment});
            break;
          }
          case IR::OP_WASMFTOHALF: {
            const auto* Op = IR->GetOp<IR::IROp_WasmFToHalf>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->RoundMode} << 8) | uint64_t{Op->Lanes});
            break;
          }
          case IR::OP_SHIFTFLAGS: {
            const auto* Op = IR->GetOp<IR::IROp_ShiftFlags>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Size) << 16) |
                                (static_cast<uint64_t>(Op->Shift) << 1) |
                                (Op->InvertCF ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_ROTATEFLAGS: {
            const auto* Op = IR->GetOp<IR::IROp_RotateFlags>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Size) << 1) | (Op->Left ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_FENCE:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Fence>(Node)->Fence));
            break;
          case IR::OP_CPUID:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(static_cast<uint8_t>(IR->GetOp<IR::IROp_CPUID>(Node)->InstSize)));
            break;
          case IR::OP_PREFETCH: {
            const auto* Op = IR->GetOp<IR::IROp_Prefetch>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (uint64_t{Op->OffsetScale} << 24) |
                                (static_cast<uint64_t>(Op->OffsetType) << 16) |
                                (static_cast<uint64_t>(static_cast<uint8_t>(Op->CacheLevel)) << 8) |
                                (Op->ForStore ? 2ULL : 0ULL) | (Op->Stream ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_CONTEXTCLEAR: {
            const auto* Op = IR->GetOp<IR::IROp_ContextClear>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Offset} << 32) | uint64_t{Op->Size});
            break;
          }
          case IR::OP_PARITY: {
            const auto* Op = IR->GetOp<IR::IROp_Parity>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->Mask ? 2ULL : 0ULL) | (Op->Invert ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_NZCVSELECTV:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_NZCVSelectV>(Node)->Cond));
            break;
          case IR::OP_NZCVSELECTINCREMENT:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_NZCVSelectIncrement>(Node)->Cond));
            break;
          case IR::OP_EXTR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_Extr>(Node)->LSB);
            break;
          case IR::OP_VEXTRACTTOGPR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VExtractToGPR>(Node)->Index);
            break;
          case IR::OP_VDUPELEMENT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VDupElement>(Node)->Index);
            break;
          case IR::OP_VINSELEMENT: {
            const auto* Op = IR->GetOp<IR::IROp_VInsElement>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->DestIdx} << 8) | uint64_t{Op->SrcIdx});
            break;
          }
          case IR::OP_VINSGPR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VInsGPR>(Node)->DestIdx);
            break;
          case IR::OP_VEXTR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VExtr>(Node)->Index);
            break;
          case IR::OP_VBLENDIMM:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VBlendImm>(Node)->Selector);
            break;
          case IR::OP_VLOADVECTORELEMENT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VLoadVectorElement>(Node)->Index);
            break;
          case IR::OP_VSTOREVECTORELEMENT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VStoreVectorElement>(Node)->Index);
            break;
          case IR::OP_VLOADVECTORMASKED: {
            const auto* Op = IR->GetOp<IR::IROp_VLoadVectorMasked>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->OffsetType) << 8) | uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_VSTOREVECTORMASKED: {
            const auto* Op = IR->GetOp<IR::IROp_VStoreVectorMasked>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->OffsetType) << 8) | uint64_t{Op->OffsetScale});
            break;
          }
          case IR::OP_VECTORIMM: {
            const auto* Op = IR->GetOp<IR::IROp_VectorImm>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Immediate} << 16) | (uint64_t{Op->ShiftAmount} << 1) | (Op->Do64BitExpansion ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_LOADNAMEDVECTORCONSTANT:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_LoadNamedVectorConstant>(Node)->Constant));
            break;
          case IR::OP_LOADNAMEDVECTORINDEXEDCONSTANT: {
            const auto* Op = IR->GetOp<IR::IROp_LoadNamedVectorIndexedConstant>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Index} << 16) | static_cast<uint64_t>(Op->Constant));
            break;
          }
          case IR::OP_VSHLI:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VShlI>(Node)->BitShift);
            break;
          case IR::OP_VUSHRI:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VUShrI>(Node)->BitShift);
            break;
          case IR::OP_VSSHRI:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VSShrI>(Node)->BitShift);
            break;
          case IR::OP_VUSHL:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VUShl>(Node)->RangeCheck ? 1ULL : 0ULL);
            break;
          case IR::OP_VUSHR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VUShr>(Node)->RangeCheck ? 1ULL : 0ULL);
            break;
          case IR::OP_VSSHR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VSShr>(Node)->RangeCheck ? 1ULL : 0ULL);
            break;
          case IR::OP_VSSHLL:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VSSHLL>(Node)->BitShift);
            break;
          case IR::OP_VSSHLL2:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VSSHLL2>(Node)->BitShift);
            break;
          case IR::OP_VUSHLL:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VUSHLL>(Node)->BitShift);
            break;
          case IR::OP_VUSHLL2:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VUSHLL2>(Node)->BitShift);
            break;
          case IR::OP_FCMP: {
            const auto* Op = IR->GetOp<IR::IROp_FCmp>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->ElementSize) << 2) |
                                (Op->SSECompare ? 2ULL : 0ULL) |
                                (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_FLOAT_FTOF: {
            const auto* Op = IR->GetOp<IR::IROp_Float_FToF>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->SrcElementSize) << 1) | (Op->SSEInstruction ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_FLOAT_TOGPR_S: {
            const auto* Op = IR->GetOp<IR::IROp_Float_ToGPR_S>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->SrcElementSize) << 1) | (Op->SSEInstruction ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_FLOAT_TOGPR_ZS: {
            const auto* Op = IR->GetOp<IR::IROp_Float_ToGPR_ZS>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->SrcElementSize) << 1) | (Op->SSEInstruction ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VECTOR_FTOI: {
            const auto* Op = IR->GetOp<IR::IROp_Vector_FToI>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Round) << 2) |
                                (Op->SSEInstruction ? 2ULL : 0ULL) |
                                (Op->SuppressPrecision ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VECTOR_FTOISIZED: {
            const auto* Op = IR->GetOp<IR::IROp_Vector_FToISized>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->IntSize) << 1) | (Op->HostRound ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VECTOR_F64TOI32: {
            const auto* Op = IR->GetOp<IR::IROp_Vector_F64ToI32>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Round) << 1) | (Op->EnsureZeroUpperHalf ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFADDSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFAddScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFSUBSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFSubScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFMULSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFMulScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFDIVSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFDivScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFMINSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFMinScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFMAXSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFMaxScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFSQRTSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFSqrtScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFRSQRTSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFRSqrtScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFRECPSCALARINSERT:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VFRecpScalarInsert>(Node)->ZeroUpperBits ? 1ULL : 0ULL);
            break;
          case IR::OP_VFTOFSCALARINSERT: {
            const auto* Op = IR->GetOp<IR::IROp_VFToFScalarInsert>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->SrcElementSize) << 1) | (Op->ZeroUpperBits ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VSTOFVECTORINSERT: {
            const auto* Op = IR->GetOp<IR::IROp_VSToFVectorInsert>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->SrcElementSize) << 16) |
                                (static_cast<uint64_t>(static_cast<uint8_t>(Op->HasTwoElements)) << 1) |
                                (Op->ZeroUpperBits ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VSTOFGPRINSERT: {
            const auto* Op = IR->GetOp<IR::IROp_VSToFGPRInsert>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->SrcElementSize) << 1) | (Op->ZeroUpperBits ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFTOISCALARINSERT: {
            const auto* Op = IR->GetOp<IR::IROp_VFToIScalarInsert>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Round) << 2) |
                                (Op->ZeroUpperBits ? 2ULL : 0ULL) |
                                (Op->SuppressPrecision ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPSCALARINSERT: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPScalarInsert>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->Op) << 2) |
                                (Op->ZeroUpperBits ? 2ULL : 0ULL) |
                                (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPEQ: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPEQ>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPNEQ: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPNEQ>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPLT: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPLT>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPGT: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPGT>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPLE: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPLE>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPORD: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPORD>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_VFCMPUNO: {
            const auto* Op = IR->GetOp<IR::IROp_VFCMPUNO>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (Op->SSEInstruction ? 2ULL : 0ULL) | (Op->Signaling ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_THUNK: {
            const auto& H = IR->GetOp<IR::IROp_Thunk>(Node)->ThunkNameHash;
            for (size_t I = 0; I < sizeof(H.data); I += 8) {
              uint64_t Word = 0;
              std::memcpy(&Word, H.data + I, 8);
              CacheKeyLo = MixU64(CacheKeyLo, Word);
            }
            break;
          }
          case IR::OP_VPCMPISTRX:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VPCMPISTRX>(Node)->Control);
            break;
          case IR::OP_VPCMPESTRX:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VPCMPESTRX>(Node)->Control);
            break;
          case IR::OP_VAESKEYGENASSIST:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_VAESKeyGenAssist>(Node)->RCON);
            break;
          case IR::OP_PCLMUL:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_PCLMUL>(Node)->Selector);
            break;
          // Universal x86_64/SSE ops with OpSize:$ payload fields (Push/Pop alone unlock ~90% of blocks!).
          case IR::OP_PUSH:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Push>(Node)->ValueSize));
            break;
          case IR::OP_PUSHTWO:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_PushTwo>(Node)->ValueSize));
            break;
          case IR::OP_POP:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Pop>(Node)->Size));
            break;
          case IR::OP_POPTWO:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_PopTwo>(Node)->Size));
            break;
          case IR::OP_VSIGNBITMASK: {
            const auto* Op = IR->GetOp<IR::IROp_VSignBitMask>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->VectorSize) << 8) | static_cast<uint64_t>(Op->LaneSize));
            break;
          }
          case IR::OP_FLOAT_FROMGPR_S:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Float_FromGPR_S>(Node)->SrcElementSize));
            break;
          case IR::OP_VECTOR_FTOF:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_Vector_FToF>(Node)->SrcElementSize));
            break;
          case IR::OP_MONOBACKPATCHERWRITE:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_MonoBackpatcherWrite>(Node)->Size));
            break;
          case IR::OP_WASMGATHERBEGIN: {
            const auto* Op = IR->GetOp<IR::IROp_WasmGatherBegin>(Node);
            CacheKeyLo = MixU64(CacheKeyLo,
                                (static_cast<uint64_t>(Op->RegisterSize) << 32) |
                                (static_cast<uint64_t>(Op->ElementSize) << 24) |
                                (static_cast<uint64_t>(Op->VectorIndexElementSize) << 16) |
                                (uint64_t{Op->DestRegister} << 8) |
                                uint64_t{Op->MaskRegister});
            break;
          }
          // Final 5 top_skip_ops reported by live Blender/Wine WAFEX_PROFILE_JIT_STAGES.
          case IR::OP_SBFE: {
            const auto* Op = IR->GetOp<IR::IROp_Sbfe>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Width} << 8) | uint64_t{Op->lsb});
            break;
          }
          case IR::OP_RMIFNZCV: {
            const auto* Op = IR->GetOp<IR::IROp_RmifNZCV>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->Rotate} << 8) | uint64_t{Op->Mask});
            break;
          }
          case IR::OP_ORLSHL:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_Orlshl>(Node)->BitShift);
            break;
          case IR::OP_CONDSUBNZCV: {
            const auto* Op = IR->GetOp<IR::IROp_CondSubNZCV>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Cond) << 8) | uint64_t{Op->FalseNZCV});
            break;
          }
          case IR::OP_SETROUNDINGMODE:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_SetRoundingMode>(Node)->SetDAZ ? 1ULL : 0ULL);
            break;
          case IR::OP_CYCLECOUNTER:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_CycleCounter>(Node)->SelfSynchronizingLoads ? 1ULL : 0ULL);
            break;
          case IR::OP_WASMX87LOADNARROW:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_WasmX87LoadNarrow>(Node)->SrcSize));
            break;
          case IR::OP_F80CMP:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_F80Cmp>(Node)->Quiet ? 1ULL : 0ULL);
            break;
          case IR::OP_F80CMPSTACK: {
            const auto* Op = IR->GetOp<IR::IROp_F80CmpStack>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (uint64_t{Op->SrcStack} << 1) | (Op->Quiet ? 1ULL : 0ULL));
            break;
          }
          case IR::OP_ORLSHR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_Orlshr>(Node)->BitShift);
            break;
          case IR::OP_ORNROR:
            CacheKeyLo = MixU64(CacheKeyLo, IR->GetOp<IR::IROp_Ornror>(Node)->BitShift);
            break;
          case IR::OP_CONDADDNZCV: {
            const auto* Op = IR->GetOp<IR::IROp_CondAddNZCV>(Node);
            CacheKeyLo = MixU64(CacheKeyLo, (static_cast<uint64_t>(Op->Cond) << 8) | uint64_t{Op->FalseNZCV});
            break;
          }
          case IR::OP_WASMX87REMAINDER:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_WasmX87Remainder>(Node)->Nearest));
            break;
          case IR::OP_WASMX87EXAMINE:
            CacheKeyLo = MixU64(CacheKeyLo, static_cast<uint64_t>(IR->GetOp<IR::IROp_WasmX87Examine>(Node)->Reduced));
            break;
          default:
            // Op carries trailing payload fields we do not explicitly canonicalize — skip caching.
            if (ProfileJitStagesEnabled()) {
              const size_t OpId = static_cast<size_t>(Header->Op);
              if (OpId < WafexJitStageProfile::MaxTrackedSkipOps) {
                GetJitStageProfile().SkipOpCounts[OpId].fetch_add(1, std::memory_order_relaxed);
              }
            }
            UseBlockCache = false;
            break;
          }
          if (!UseBlockCache) {
            break;
          }
        }
      }
      if (!UseBlockCache) {
        break;
      }
    }
    constexpr uint32_t BlobMagic = 0x42584657U; // "WFXB"
    constexpr size_t HeaderBytes = 28u;
    constexpr size_t BranchHintWireBytes = 5u; // uint32_t Offset + uint8_t Value (no padding)
    static_assert(sizeof(CodeEmitter::BranchHint::Offset) == 4 && sizeof(CodeEmitter::BranchHint::Value) == 1);
    const bool Prof = ProfileJitStagesEnabled();
    const uint64_t LookupStartNs = Prof ? JitStageNowNs() : 0;
    std::vector<uint8_t> CachedBlob;
    if (UseBlockCache &&
        BlockCache.Lookup(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(GuestArch), CachedBlob) &&
        CachedBlob.size() >= HeaderBytes) {
      uint32_t Magic = 0;
      uint32_t NumImports = 0;
      uint32_t NumHints = 0;
      uint32_t NumGuestEntries = 0;
      uint32_t NumExtraCodePages = 0;
      uint32_t NumHelpers = 0;
      uint32_t BodySize = 0;
      std::memcpy(&Magic, CachedBlob.data() + 0, 4);
      std::memcpy(&NumImports, CachedBlob.data() + 4, 4);
      std::memcpy(&NumHints, CachedBlob.data() + 8, 4);
      std::memcpy(&NumGuestEntries, CachedBlob.data() + 12, 4);
      std::memcpy(&NumExtraCodePages, CachedBlob.data() + 16, 4);
      std::memcpy(&NumHelpers, CachedBlob.data() + 20, 4);
      std::memcpy(&BodySize, CachedBlob.data() + 24, 4);
      const uint64_t FixedPrefix =
        uint64_t{HeaderBytes} +
        uint64_t{NumImports} * 4ULL +
        uint64_t{NumHints} * uint64_t{BranchHintWireBytes} +
        uint64_t{NumGuestEntries} * 8ULL +
        uint64_t{NumExtraCodePages} * 8ULL +
        uint64_t{BodySize};
      // Each serialized InternalHelper carries at least four u32 headers (16 bytes);
      // reject inflated NumHelpers before calling InternalHelpers.reserve(NumHelpers).
      if (Magic == BlobMagic && BodySize > 0 && FixedPrefix <= CachedBlob.size() &&
          uint64_t{NumHelpers} * 16ULL <= CachedBlob.size() - FixedPrefix) {
        size_t Off = HeaderBytes;
        Compilation.UsedImports.resize(NumImports);
        if (NumImports > 0) {
          std::memcpy(Compilation.UsedImports.data(), CachedBlob.data() + Off, size_t{NumImports} * 4u);
          Off += size_t{NumImports} * 4u;
        }
        Compilation.BranchHints.resize(NumHints);
        for (uint32_t I = 0; I < NumHints; ++I) {
          std::memcpy(&Compilation.BranchHints[I].Offset, CachedBlob.data() + Off, 4u);
          Compilation.BranchHints[I].Value = CachedBlob[Off + 4u];
          Off += BranchHintWireBytes;
        }
        Compilation.GuestEntries.resize(NumGuestEntries);
        if (NumGuestEntries > 0) {
          std::memcpy(Compilation.GuestEntries.data(), CachedBlob.data() + Off, size_t{NumGuestEntries} * 8u);
          Off += size_t{NumGuestEntries} * 8u;
        }
        Compilation.ExtraCodePages.resize(NumExtraCodePages);
        if (NumExtraCodePages > 0) {
          std::memcpy(Compilation.ExtraCodePages.data(), CachedBlob.data() + Off, size_t{NumExtraCodePages} * 8u);
          Off += size_t{NumExtraCodePages} * 8u;
        }
        Compilation.FunctionBody.assign(CachedBlob.data() + Off, CachedBlob.data() + Off + BodySize);
        Off += BodySize;
        // Deserialize InternalHelpers (each self-contained inside the single-block module).
        bool HelpersOk = true;
        Compilation.InternalHelpers.clear();
        Compilation.InternalHelpers.reserve(NumHelpers);
        for (uint32_t H = 0; H < NumHelpers; ++H) {
          auto ReadU32 = [&](uint32_t& Out) -> bool {
            if (CachedBlob.size() - Off < 4u) {
              return false;
            }
            std::memcpy(&Out, CachedBlob.data() + Off, 4u);
            Off += 4u;
            return true;
          };
          uint32_t NumParams = 0, NumResults = 0, HHints = 0, HBodySize = 0;
          if (!ReadU32(NumParams) || CachedBlob.size() - Off < NumParams) {
            HelpersOk = false;
            break;
          }
          WasmCompiledInternalHelper Helper {};
          Helper.Type.Params.resize(NumParams);
          for (uint32_t I = 0; I < NumParams; ++I) {
            Helper.Type.Params[I] = static_cast<CodeEmitter::ValType>(CachedBlob[Off++]);
          }
          if (!ReadU32(NumResults) || CachedBlob.size() - Off < NumResults) {
            HelpersOk = false;
            break;
          }
          Helper.Type.Results.resize(NumResults);
          for (uint32_t I = 0; I < NumResults; ++I) {
            Helper.Type.Results[I] = static_cast<CodeEmitter::ValType>(CachedBlob[Off++]);
          }
          if (!ReadU32(HHints) || uint64_t{HHints} * uint64_t{BranchHintWireBytes} > CachedBlob.size() - Off) {
            HelpersOk = false;
            break;
          }
          Helper.BranchHints.resize(HHints);
          for (uint32_t I = 0; I < HHints; ++I) {
            std::memcpy(&Helper.BranchHints[I].Offset, CachedBlob.data() + Off, 4u);
            Helper.BranchHints[I].Value = CachedBlob[Off + 4u];
            Off += BranchHintWireBytes;
          }
          if (!ReadU32(HBodySize) || HBodySize > CachedBlob.size() - Off) {
            HelpersOk = false;
            break;
          }
          Helper.Body.assign(CachedBlob.data() + Off, CachedBlob.data() + Off + HBodySize);
          Off += HBodySize;
          Compilation.InternalHelpers.push_back(std::move(Helper));
        }
        if (HelpersOk && Off == CachedBlob.size()) {
          Compilation.GuestEntry = Entry;
          CacheHit = true;
        } else {
          Compilation = {};
        }
      }
    }
    if (Prof) {
      auto& P = GetJitStageProfile();
      P.TotalBlocks.fetch_add(1, std::memory_order_relaxed);
      P.CacheLookupNs.fetch_add(JitStageNowNs() - LookupStartNs, std::memory_order_relaxed);
      if (CacheHit) {
        P.CacheHits.fetch_add(1, std::memory_order_relaxed);
      } else {
        P.CacheMisses.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  static const bool ValidateBlockCache = []() {
    const char* Env = std::getenv("WAFEX_PERSISTENT_BLOCK_CACHE_VALIDATE");
    return Env != nullptr && Env[0] == '1';
  }();
  if (CacheHit && ValidateBlockCache) {
    const Wasm64IRCompileResult Fresh =
      CompileWasm64IR(*IR, Entry, CheckTF, CachedThunkImport, EffectiveImports, GuestAddressSize, EffectiveReadOnlyReader);
    auto LogMismatch = [&](const char* Field, size_t Offset, size_t CachedSz, size_t FreshSz) {
      char Buf[256];
      const int Len = std::snprintf(
        Buf, sizeof(Buf),
        "[wafex-block-cache-validate] MISMATCH entry=0x%llx field=%s off=%zu cached_sz=%zu fresh_sz=%zu\n",
        static_cast<unsigned long long>(Entry), Field, Offset, CachedSz, FreshSz);
      if (Len > 0) {
        (void)::write(STDERR_FILENO, Buf, static_cast<size_t>(std::min(Len, static_cast<int>(sizeof(Buf) - 1))));
      }
    };
    if (Compilation.FunctionBody != Fresh.FunctionBody) {
      const size_t MinSz = std::min(Compilation.FunctionBody.size(), Fresh.FunctionBody.size());
      size_t DiffOff = MinSz;
      for (size_t I = 0; I < MinSz; ++I) {
        if (Compilation.FunctionBody[I] != Fresh.FunctionBody[I]) {
          DiffOff = I;
          break;
        }
      }
      LogMismatch("FunctionBody", DiffOff, Compilation.FunctionBody.size(), Fresh.FunctionBody.size());
    }
    if (Compilation.UsedImports != Fresh.UsedImports) {
      LogMismatch("UsedImports", 0, Compilation.UsedImports.size(), Fresh.UsedImports.size());
    }
    bool HintsMatch = (Compilation.BranchHints.size() == Fresh.BranchHints.size());
    for (size_t I = 0; HintsMatch && I < Compilation.BranchHints.size(); ++I) {
      if (Compilation.BranchHints[I].Offset != Fresh.BranchHints[I].Offset ||
          Compilation.BranchHints[I].Value != Fresh.BranchHints[I].Value) {
        HintsMatch = false;
      }
    }
    if (!HintsMatch) {
      LogMismatch("BranchHints", 0, Compilation.BranchHints.size(), Fresh.BranchHints.size());
    }
    if (Compilation.GuestEntries != Fresh.GuestEntries) {
      LogMismatch("GuestEntries", 0, Compilation.GuestEntries.size(), Fresh.GuestEntries.size());
    }
    if (Compilation.ExtraCodePages != Fresh.ExtraCodePages) {
      LogMismatch("ExtraCodePages", 0, Compilation.ExtraCodePages.size(), Fresh.ExtraCodePages.size());
    }
    bool HelpersMatch = (Compilation.InternalHelpers.size() == Fresh.InternalHelpers.size());
    size_t HelperDiff = 0;
    for (size_t I = 0; HelpersMatch && I < Compilation.InternalHelpers.size(); ++I) {
      const auto& C = Compilation.InternalHelpers[I];
      const auto& F = Fresh.InternalHelpers[I];
      bool HHintsOk = (C.BranchHints.size() == F.BranchHints.size());
      for (size_t J = 0; HHintsOk && J < C.BranchHints.size(); ++J) {
        if (C.BranchHints[J].Offset != F.BranchHints[J].Offset || C.BranchHints[J].Value != F.BranchHints[J].Value) {
          HHintsOk = false;
        }
      }
      if (C.Type.Params != F.Type.Params || C.Type.Results != F.Type.Results || !HHintsOk || C.Body != F.Body) {
        HelpersMatch = false;
        HelperDiff = I;
      }
    }
    if (!HelpersMatch) {
      LogMismatch("InternalHelpers", HelperDiff, Compilation.InternalHelpers.size(), Fresh.InternalHelpers.size());
    }
  }
  if (!CacheHit) {
    if (!UseBlockCache && !EffectiveImports.DirectFunctionBaseIndex.has_value()) {
      EffectiveImports.DirectFunctionBaseIndex = Manager->NextDefinedFunctionIndex();
    }
    const bool Prof = ProfileJitStagesEnabled();
    const uint64_t LowerStartNs = Prof ? JitStageNowNs() : 0;
    Compilation =
      CompileWasm64IR(*IR, Entry, CheckTF, CachedThunkImport, EffectiveImports, GuestAddressSize, EffectiveReadOnlyReader);
    if (Prof) {
      GetJitStageProfile().WasmLowerNs.fetch_add(JitStageNowNs() - LowerStartNs, std::memory_order_relaxed);
    }
    // Support single-block, multiblock (GuestEntries + ExtraCodePages), AND FastMem InternalHelpers.
    // When UseBlockCache is true, DirectFunctionBaseIndex is unset so helper indices are strictly
    // UsedImports.size() + 1 + HelperSlot (100% self-contained inside the created module).
    if (UseBlockCache && !Compilation.FunctionBody.empty()) {
      constexpr uint32_t BlobMagic = 0x42584657U; // "WFXB"
      constexpr size_t HeaderBytes = 28u;
      constexpr size_t BranchHintWireBytes = 5u; // uint32_t Offset + uint8_t Value (no padding)
      static_assert(sizeof(CodeEmitter::BranchHint::Offset) == 4 && sizeof(CodeEmitter::BranchHint::Value) == 1);
      const uint32_t NumImports = static_cast<uint32_t>(Compilation.UsedImports.size());
      const uint32_t NumHints = static_cast<uint32_t>(Compilation.BranchHints.size());
      const uint32_t NumGuestEntries = static_cast<uint32_t>(Compilation.GuestEntries.size());
      const uint32_t NumExtraCodePages = static_cast<uint32_t>(Compilation.ExtraCodePages.size());
      const uint32_t NumHelpers = static_cast<uint32_t>(Compilation.InternalHelpers.size());
      const uint32_t BodySize = static_cast<uint32_t>(Compilation.FunctionBody.size());
      uint64_t TotalBytes =
        uint64_t{HeaderBytes} +
        uint64_t{NumImports} * 4ULL +
        uint64_t{NumHints} * uint64_t{BranchHintWireBytes} +
        uint64_t{NumGuestEntries} * 8ULL +
        uint64_t{NumExtraCodePages} * 8ULL +
        uint64_t{BodySize};
      for (const auto& Helper : Compilation.InternalHelpers) {
        TotalBytes += 16ULL +
          uint64_t{Helper.Type.Params.size()} +
          uint64_t{Helper.Type.Results.size()} +
          uint64_t{Helper.BranchHints.size()} * uint64_t{BranchHintWireBytes} +
          uint64_t{Helper.Body.size()};
      }
      if (TotalBytes > BlockCache.MaxEntryBytes() && Prof) {
        GetJitStageProfile().SkipCap.fetch_add(1, std::memory_order_relaxed);
      }
      if (TotalBytes <= BlockCache.MaxEntryBytes()) {
        std::vector<uint8_t> Blob(static_cast<size_t>(TotalBytes));
        std::memcpy(Blob.data() + 0, &BlobMagic, 4);
        std::memcpy(Blob.data() + 4, &NumImports, 4);
        std::memcpy(Blob.data() + 8, &NumHints, 4);
        std::memcpy(Blob.data() + 12, &NumGuestEntries, 4);
        std::memcpy(Blob.data() + 16, &NumExtraCodePages, 4);
        std::memcpy(Blob.data() + 20, &NumHelpers, 4);
        std::memcpy(Blob.data() + 24, &BodySize, 4);
        size_t Off = HeaderBytes;
        if (NumImports > 0) {
          std::memcpy(Blob.data() + Off, Compilation.UsedImports.data(), size_t{NumImports} * 4u);
          Off += size_t{NumImports} * 4u;
        }
        for (uint32_t I = 0; I < NumHints; ++I) {
          std::memcpy(Blob.data() + Off, &Compilation.BranchHints[I].Offset, 4u);
          Blob[Off + 4u] = Compilation.BranchHints[I].Value;
          Off += BranchHintWireBytes;
        }
        if (NumGuestEntries > 0) {
          std::memcpy(Blob.data() + Off, Compilation.GuestEntries.data(), size_t{NumGuestEntries} * 8u);
          Off += size_t{NumGuestEntries} * 8u;
        }
        if (NumExtraCodePages > 0) {
          std::memcpy(Blob.data() + Off, Compilation.ExtraCodePages.data(), size_t{NumExtraCodePages} * 8u);
          Off += size_t{NumExtraCodePages} * 8u;
        }
        std::memcpy(Blob.data() + Off, Compilation.FunctionBody.data(), BodySize);
        Off += BodySize;
        for (const auto& Helper : Compilation.InternalHelpers) {
          const uint32_t NumParams = static_cast<uint32_t>(Helper.Type.Params.size());
          std::memcpy(Blob.data() + Off, &NumParams, 4u);
          Off += 4u;
          for (uint32_t I = 0; I < NumParams; ++I) {
            Blob[Off++] = static_cast<uint8_t>(Helper.Type.Params[I]);
          }
          const uint32_t NumResults = static_cast<uint32_t>(Helper.Type.Results.size());
          std::memcpy(Blob.data() + Off, &NumResults, 4u);
          Off += 4u;
          for (uint32_t I = 0; I < NumResults; ++I) {
            Blob[Off++] = static_cast<uint8_t>(Helper.Type.Results[I]);
          }
          const uint32_t HHints = static_cast<uint32_t>(Helper.BranchHints.size());
          std::memcpy(Blob.data() + Off, &HHints, 4u);
          Off += 4u;
          for (uint32_t I = 0; I < HHints; ++I) {
            std::memcpy(Blob.data() + Off, &Helper.BranchHints[I].Offset, 4u);
            Blob[Off + 4u] = Helper.BranchHints[I].Value;
            Off += BranchHintWireBytes;
          }
          const uint32_t HBodySize = static_cast<uint32_t>(Helper.Body.size());
          std::memcpy(Blob.data() + Off, &HBodySize, 4u);
          Off += 4u;
          if (HBodySize > 0) {
            std::memcpy(Blob.data() + Off, Helper.Body.data(), HBodySize);
            Off += HBodySize;
          }
        }
        if (BlockCache.Store(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(GuestArch), Blob) && Prof) {
          GetJitStageProfile().CacheStores.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  }
  static const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();
  const CodeEmitter::WasmFunctionBody Body {Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  fextl::vector<WasmInternalHelper> InternalHelpers;
  InternalHelpers.reserve(Compilation.InternalHelpers.size());
  for (const auto& Helper : Compilation.InternalHelpers) {
    InternalHelpers.push_back(
      {Helper.Type, {Helper.Body.data(), Helper.Body.size()}, std::span<const CodeEmitter::BranchHint>{Helper.BranchHints}});
  }
  const CodeHandle Handle = Manager->CreateFunction(
    Body, BlockType, nullptr, std::span<const uint32_t>{Compilation.UsedImports},
    std::span<const WasmInternalHelper>{InternalHelpers},
    std::span<const CodeEmitter::BranchHint>{Compilation.BranchHints});
  const bool ProfFlush = ProfileJitStagesEnabled();
  const uint64_t FlushStartNs = ProfFlush ? JitStageNowNs() : 0;
  const bool Flushed = Handle.Valid() && Manager->Flush();
  if (ProfFlush) {
    GetJitStageProfile().ArenaFlushNs.fetch_add(JitStageNowNs() - FlushStartNs, std::memory_order_relaxed);
  }
  const auto Slot = Flushed ? Manager->ResolveFunction(Handle) : std::nullopt;
  if (!Slot.has_value()) {
    if (Handle.Valid()) {
      Manager->DestroyFunction(Handle);
    }
    CompiledCode Failed {};
    Failed.WasmStatus = WasmArtifactStatus::Failed;
    return Failed;
  }

  CompiledCode Result {};
  Result.WasmEntrypoints.emplace(Compilation.GuestEntry, Handle);
  for (const uint64_t GuestEntry : Compilation.GuestEntries) {
    Result.WasmEntrypoints.emplace(GuestEntry, Handle);
  }
  Result.WasmStatus = WasmArtifactStatus::Ready;
  SlotToHandle.insert_or_assign(*Slot, Handle);
  LastExtraCodePages = std::move(Compilation.ExtraCodePages);
  return Result;
}

fextl::vector<FEXCore::CPU::Relocation> Wasm64JITCore::TakeRelocations(uint64_t GuestBaseAddress) {
  (void)GuestBaseAddress;
  return {};
}

void Wasm64JITCore::ClearCache() {
  WafexBumpTailCacheEpoch();
  fextl::vector<CodeHandle> Handles;
  Handles.reserve(SlotToHandle.size());
  for (const auto& [Slot, Handle] : SlotToHandle) {
    (void)Slot;
    Handles.push_back(Handle);
  }
  SlotToHandle.clear();
  Manager->DestroyFunctions(Handles);
  (void)Manager->Flush();
}

void Wasm64JITCore::RetireSlots(std::span<const uint64_t> SortedSlots) {
  WafexBumpTailCacheEpoch();
  fextl::vector<CodeHandle> Retiring;
  Retiring.reserve(SortedSlots.size());
  for (const uint64_t Slot : SortedSlots) {
    if (const auto It = SlotToHandle.find(Slot); It != SlotToHandle.end()) {
      Retiring.push_back(It->second);
      SlotToHandle.erase(It);
    }
  }
  Manager->DestroyFunctions(Retiring);
  (void)Manager->Flush();
}

void Wasm64JITCore::RegisterAdoptedSlot(uint64_t Slot, CodeHandle Handle) {
  if (Handle.Valid()) {
    SlotToHandle.insert_or_assign(Slot, Handle);
  }
}

void Wasm64JITCore::AttachPersistentRuntime(CodeManager& PersistentManager,
                                            fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots) {
  Manager = &PersistentManager;
  SlotToHandle.swap(PersistentSlots);
  ImportsCached = false;
}

void Wasm64JITCore::DetachPersistentRuntime(fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                                            CodeManager* FallbackManager) {
  PersistentSlots.swap(SlotToHandle);
  SlotToHandle.clear();
  if (FallbackManager != nullptr) {
    Manager = FallbackManager;
  }
  ImportsCached = false;
}

void RetireWasm64Slots(CPUBackend& Backend, std::span<const uint64_t> SortedSlots) {
  static_cast<Wasm64JITCore&>(Backend).RetireSlots(SortedSlots);
}

void RegisterWasm64AdoptedSlot(CPUBackend& Backend, uint64_t Slot, CodeHandle Handle) {
  static_cast<Wasm64JITCore&>(Backend).RegisterAdoptedSlot(Slot, Handle);
}

void AttachWasm64PersistentRuntime(CPUBackend& Backend, CodeManager& PersistentManager,
                                 fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots) {
  static_cast<Wasm64JITCore&>(Backend).AttachPersistentRuntime(PersistentManager, PersistentSlots);
}

void DetachWasm64PersistentRuntime(CPUBackend& Backend, fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                                 CodeManager* FallbackManager) {
  static_cast<Wasm64JITCore&>(Backend).DetachPersistentRuntime(PersistentSlots, FallbackManager);
}

fextl::vector<uint64_t> Wasm64JITCore::TakeExtraCodePages() {
  fextl::vector<uint64_t> Result = std::move(LastExtraCodePages);
  LastExtraCodePages.clear();
  return Result;
}

fextl::vector<uint64_t> TakeWasm64ExtraCodePages(CPUBackend& Backend) {
  return static_cast<Wasm64JITCore&>(Backend).TakeExtraCodePages();
}

fextl::unique_ptr<CPUBackend>
CreateWasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager) {
  return fextl::make_unique<Wasm64JITCore>(Context, Thread, CodeManager);
}

} // namespace FEXCore::CPU
