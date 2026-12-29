// SPDX-License-Identifier: MIT
#include "Interface/Context/ContextRuntime.h"

#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/Frontend.h"
#include "Interface/Core/JIT/DebugData.h"
#include "Interface/Core/Backend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Interface/Core/GeneratedCodeFork.h"
#include "Interface/Core/GuestPreIRCache.h"
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Interface/Core/TailCache.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unistd.h>
#include <utility>

namespace FEXCore::Context {
namespace {
struct WorkerPersistentCodeCache {
  ContextImpl* OwnerCTX {nullptr};
  std::shared_ptr<void> Runtime;
  fextl::unique_ptr<GuestToHostMap> SharedMap;
  fextl::unordered_map<uint64_t, CPU::CodeHandle> SlotToHandle;
  uint64_t LastInvalidationEpoch {0};
  bool Attached {false};
};

thread_local std::unique_ptr<WorkerPersistentCodeCache> ThreadWorkerCodeCache;

void ClearWorkerCodeCacheEntries(WorkerPersistentCodeCache& Cache) {
  if (Cache.SharedMap) {
    auto Lock = Cache.SharedMap->AcquireWriteLock();
    Cache.SharedMap->ClearCache(Lock);
  }
  if (Cache.Runtime) {
    ClearWasmWorkerRuntimeHandles(Cache.Runtime.get(), Cache.SlotToHandle);
  }
}

void DestroyWorkerCodeCache(std::unique_ptr<WorkerPersistentCodeCache>& Cache) noexcept {
  if (!Cache) {
    return;
  }
  ClearWorkerCodeCacheEntries(*Cache);
  Cache->SharedMap.reset();
  Cache->Runtime.reset();
  Cache.reset();
}
} // namespace

void ContextImpl::WasmThreadRuntime::ClearRuntimeHandles(WasmThreadRuntime& Runtime,
                                                         fextl::unordered_map<uint64_t, CPU::CodeHandle>& SlotToHandle) {
  Runtime.SingleStepBlocks.clear();
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  Runtime.SlotReverseIndex.clear();
#endif
  if (!SlotToHandle.empty()) {
    fextl::vector<CPU::CodeHandle> Handles;
    Handles.reserve(SlotToHandle.size());
    for (const auto& [Slot, Handle] : SlotToHandle) {
      (void)Slot;
      Handles.push_back(Handle);
    }
    SlotToHandle.clear();
    Runtime.Manager.DestroyFunctions(Handles);
    (void)Runtime.Manager.Flush();
  }
}

bool ContextImpl::WasmThreadRuntime::AttachWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                                          std::shared_ptr<void>& SavedTempRuntime) {
  if (!Thread || !Thread->LookupCache || !Thread->CPUBackend) {
    return false;
  }

  auto CodeLock = GuardSignalDeferringSection<std::unique_lock>(Context.CodeInvalidationMutex, Thread);
  std::scoped_lock lk {Context.CodeBufferListLock};

  if (ThreadWorkerCodeCache && ThreadWorkerCodeCache->Attached) {
    return false;
  }
  if (ThreadWorkerCodeCache && ThreadWorkerCodeCache->OwnerCTX != &Context) {
    DestroyWorkerCodeCache(ThreadWorkerCodeCache);
  }

  const uint64_t CurrentEpoch = CPU::GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  if (ThreadWorkerCodeCache != nullptr) {
    if (ThreadWorkerCodeCache->LastInvalidationEpoch != CurrentEpoch) {
      ClearWorkerCodeCacheEntries(*ThreadWorkerCodeCache);
      ThreadWorkerCodeCache->LastInvalidationEpoch = CurrentEpoch;
    }

    auto TypedRuntime = std::static_pointer_cast<WasmThreadRuntime>(ThreadWorkerCodeCache->Runtime);
    auto It = Context.WasmRuntimes.find(Thread);
    if (It != Context.WasmRuntimes.end()) {
      SavedTempRuntime = std::move(It->second);
    }
    Context.WasmRuntimes[Thread] = TypedRuntime;

    Thread->LookupCache->WasmOwnedShared.swap(ThreadWorkerCodeCache->SharedMap);
    Thread->LookupCache->Shared = Thread->LookupCache->WasmOwnedShared.get();

    CPU::AttachWasm64PersistentRuntime(*Thread->CPUBackend, TypedRuntime->Manager,
                                       ThreadWorkerCodeCache->SlotToHandle);
    ThreadWorkerCodeCache->Attached = true;
    return true;
  }

  std::shared_ptr<WasmThreadRuntime> Runtime;
  auto It = Context.WasmRuntimes.find(Thread);
  if (It == Context.WasmRuntimes.end() || !It->second) {
    Runtime = std::make_shared<WasmThreadRuntime>();
    Context.WasmRuntimes[Thread] = Runtime;
  } else {
    Runtime = It->second;
  }

  ThreadWorkerCodeCache = std::make_unique<WorkerPersistentCodeCache>();
  ThreadWorkerCodeCache->OwnerCTX = &Context;
  ThreadWorkerCodeCache->Runtime = std::move(Runtime);
  ThreadWorkerCodeCache->LastInvalidationEpoch = CurrentEpoch;
  ThreadWorkerCodeCache->Attached = true;
  return true;
}

void ContextImpl::WasmThreadRuntime::DetachWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                                          std::shared_ptr<void>& SavedTempRuntime) {
  if (!Thread || !Thread->LookupCache || !Thread->CPUBackend || !ThreadWorkerCodeCache ||
      !ThreadWorkerCodeCache->Attached) {
    return;
  }

  auto CodeLock = GuardSignalDeferringSection<std::unique_lock>(Context.CodeInvalidationMutex, Thread);
  std::scoped_lock lk {Context.CodeBufferListLock};

  auto TypedRuntime = std::static_pointer_cast<WasmThreadRuntime>(ThreadWorkerCodeCache->Runtime);
  auto TypedSaved = std::static_pointer_cast<WasmThreadRuntime>(SavedTempRuntime);
  SavedTempRuntime.reset();
  CPU::CodeManager* FallbackManager =
    TypedSaved ? &TypedSaved->Manager : &TypedRuntime->Manager;
  CPU::DetachWasm64PersistentRuntime(*Thread->CPUBackend, ThreadWorkerCodeCache->SlotToHandle, FallbackManager);

  if (!ThreadWorkerCodeCache->SharedMap) {
    ThreadWorkerCodeCache->SharedMap = fextl::make_unique<GuestToHostMap>();
  }
  Thread->LookupCache->WasmOwnedShared.swap(ThreadWorkerCodeCache->SharedMap);
  Thread->LookupCache->Shared = Thread->LookupCache->WasmOwnedShared.get();

  if (TypedSaved) {
    Context.WasmRuntimes[Thread] = std::move(TypedSaved);
  } else {
    Context.WasmRuntimes.erase(Thread);
  }

  ThreadWorkerCodeCache->LastInvalidationEpoch = CPU::GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  ThreadWorkerCodeCache->Attached = false;
}

void ContextImpl::WasmThreadRuntime::DestroyCurrentWorkerCodeCache() noexcept {
  DestroyWorkerCodeCache(ThreadWorkerCodeCache);
}

ScopedWasmWorkerCodeCache::ScopedWasmWorkerCodeCache(ContextImpl* Context, Core::InternalThreadState* Thread, bool Enable)
  : Context {Context}
  , Thread {Thread} {
  if (Enable && Context != nullptr && Thread != nullptr) {
    Active = AttachWasmWorkerCodeCache(*Context, Thread, SavedTempRuntime);
  }
}

ScopedWasmWorkerCodeCache::~ScopedWasmWorkerCodeCache() {
  if (Active && Context != nullptr && Thread != nullptr) {
    DetachWasmWorkerCodeCache(*Context, Thread, SavedTempRuntime);
  }
}

#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
bool ContextImpl::WasmThreadRuntime::ResetAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread) {
  if (!Thread || !Thread->LookupCache || !Thread->CPUBackend) {
    return false;
  }
  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock Lock {Context.CodeBufferListLock};
    const auto It = Context.WasmRuntimes.find(Thread);
    if (It == Context.WasmRuntimes.end() || !It->second) {
      return false;
    }
    Runtime = It->second;
  }
  // The child owns copied C++ cache state, but its Worker never owned the
  // parent's host arena. Detach that ID before retiring the copied handles.
  if (!Runtime->Transport.BeginForkChildReset()) {
    return false;
  }
  {
    auto LookupLock = Thread->LookupCache->AcquireWriteLock();
    Thread->LookupCache->ClearCache(LookupLock);
  }
  Runtime->SingleStepBlocks.clear();
  Runtime->SlotReverseIndex.clear();
  Thread->CPUBackend->ClearCache();
  CPU::WafexBumpTailCacheEpoch();
  CPU::WafexBumpGuestMemoryEpoch();
  CPU::WafexClearGuestMemoryPageCache();
  CPU::WafexResetActiveThreadCountAfterFork();
  return Runtime->Transport.FinishForkChildReset();
}

bool ContextImpl::WasmThreadRuntime::ResetForExec(ContextImpl& Context, Core::InternalThreadState* Thread,
                                                  bool PreserveCodeCache) {
  if (!Thread || !Thread->LookupCache || !Thread->CPUBackend) {
    return false;
  }
  if (!PreserveCodeCache) {
    std::shared_ptr<WasmThreadRuntime> Runtime;
    {
      std::scoped_lock Lock {Context.CodeBufferListLock};
      const auto It = Context.WasmRuntimes.find(Thread);
      if (It == Context.WasmRuntimes.end() || !It->second) {
        return false;
      }
      Runtime = It->second;
    }
    {
      auto LookupLock = Thread->LookupCache->AcquireWriteLock();
      Thread->LookupCache->ClearCache(LookupLock);
    }
    Runtime->SingleStepBlocks.clear();
    Runtime->SlotReverseIndex.clear();
    Thread->CPUBackend->ClearCache();
    CPU::WafexBumpTailCacheEpoch();
  }
  CPU::WafexBumpGuestMemoryEpoch();
  CPU::WafexClearGuestMemoryPageCache();
  return true;
}
#endif

CPU::WasmGuestAddressSpace& ContextImpl::GetWasmAddressSpace() {
  std::scoped_lock lk {CodeBufferListLock};
  if (!WasmAddressSpace) {
    WasmAddressSpace = std::make_shared<CPU::WasmGuestAddressSpace>();
  }
  return *WasmAddressSpace;
}

CPU::CodeManager& ContextImpl::GetWasmCodeManager(Core::InternalThreadState* Thread) {
  if (!Thread || !Thread->CurrentFrame || Thread->CTX != this) {
    ERROR_AND_DIE_FMT("Invalid Wasm code manager owner");
  }

  // Initialize the Context-owned address space before taking the runtime map
  // lock. GetWasmAddressSpace uses that same lock for lazy construction.
  if (!Thread->CurrentFrame->WasmAddressSpace) {
    Thread->CurrentFrame->WasmAddressSpace = &GetWasmAddressSpace();
  }

  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock lk {CodeBufferListLock};
    auto It = WasmRuntimes.find(Thread);
    if (It == WasmRuntimes.end()) {
      Runtime = std::make_shared<WasmThreadRuntime>();
      WasmRuntimes.emplace(Thread, Runtime);
    } else {
      Runtime = It->second;
      if (!Runtime) {
        Runtime = std::make_shared<WasmThreadRuntime>();
        It->second = Runtime;
      }
    }
  }
  return Runtime->Manager;
}

std::shared_ptr<void> ContextImpl::DetachWasmThreadRuntime(Core::InternalThreadState* Thread) {
  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock lk {CodeBufferListLock};
    auto It = WasmRuntimes.find(Thread);
    if (It != WasmRuntimes.end()) {
      Runtime = std::move(It->second);
      WasmRuntimes.erase(It);
    }
  }
  return Runtime;
}

uintptr_t ContextImpl::CompileWasmBlockToSlot(Core::CpuStateFrame* Frame, uint64_t GuestRIP, uint64_t MaxInst) {
  auto Handle = CompileWasmBlock(Frame, GuestRIP, MaxInst);
  return Handle ? GetWasmCodeManager(Frame->Thread).ResolveFunction(*Handle).value_or(0) : 0;
}

std::optional<CPU::CodeHandle> ContextImpl::CompileWasmBlock(Core::CpuStateFrame* Frame, uint64_t GuestRIP, uint64_t MaxInst) {
  if (!Frame || !Frame->Thread || !Frame->Thread->LookupCache || !Frame->Thread->FrontendDecoder || !SyscallHandler) {
    return std::nullopt;
  }
  auto* Thread = Frame->Thread;
  GuestRIP = FEX::HLE::WafexNormalizeCodeSegmentRIP(Frame, Config.Is64BitMode, GuestRIP);
  SyscallHandler->PreCompile();
  if (!Thread->CurrentFrame->WasmAddressSpace) {
    Thread->CurrentFrame->WasmAddressSpace = &GetWasmAddressSpace();
  }
  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock lk {CodeBufferListLock};
    auto It = WasmRuntimes.find(Thread);
    if (It == WasmRuntimes.end() || !It->second) {
      Runtime = std::make_shared<WasmThreadRuntime>();
      WasmRuntimes[Thread] = Runtime;
    } else {
      Runtime = It->second;
    }
  }
  auto& Manager = Runtime->Manager;
  const bool SingleStep = Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] != 0 || MaxInst == 1;
  if (SingleStep) {
    MaxInst = 1;
  } else {
    if (MaxInst == 0) {
      MaxInst = Config.MaxInstPerBlock;
    }
    static const uint64_t WasmMaxInstructionsPerBlock = []() -> uint64_t {
      if (const char* Env = std::getenv("WAFEX_MAX_INST_PER_BLOCK"); Env && *Env) {
        char* End = nullptr;
        const unsigned long long Parsed = std::strtoull(Env, &End, 10);
        if (End != Env && *End == '\0' && Parsed >= 1 && Parsed <= 65536) {
          return static_cast<uint64_t>(Parsed);
        }
      }
      return 0;
    }();
    if (WasmMaxInstructionsPerBlock != 0) {
      MaxInst = std::min(MaxInst, WasmMaxInstructionsPerBlock);
    }
  }
  const bool Is64BitCode = FEX::HLE::WafexIs64BitCodeSegment(Frame, Config.Is64BitMode);
  const uint64_t CacheKey = FEX::HLE::WafexCodeCacheKey(Frame, Config.Is64BitMode, GuestRIP);

  const bool UseSoftwareMTrack =
    !HostFeatures.SupportsCodeByteValidation &&
    Config.SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK &&
    !SingleStep &&
    Frame->WasmAddressSpace != nullptr &&
    Frame->WasmAddressSpace->PermissionsEnabledFast();

  constexpr uint32_t MaxMTrackCompileAttempts = 64;
  for (uint32_t Attempt = 0; Attempt < MaxMTrackCompileAttempts; ++Attempt) {
    if (Attempt >= 4) {
      // Yield before re-acquiring CodeInvalidationMutex so concurrent SMC writers make progress.
      std::this_thread::yield();
    }
    fextl::vector<uint64_t> RetryInvalidatePages;
    {
      auto Lock = GuardSignalDeferringSection<std::shared_lock>(CodeInvalidationMutex, Thread);
      if (auto Cached = Thread->LookupCache->FindWasmBlock(Thread, CacheKey)) {
        if (!Manager.ResolveFunction(*Cached).has_value()) {
          ERROR_AND_DIE_FMT("Cached Wasm code handle is not callable");
        }
        const auto StepBlock = Runtime->SingleStepBlocks.find(CacheKey);
        const bool IsCachedSingleStep = StepBlock != Runtime->SingleStepBlocks.end() && StepBlock->second == Cached->Id();
        if (!SingleStep && !IsCachedSingleStep) {
          return Cached;
        }
        if (SingleStep && IsCachedSingleStep) {
          return Cached;
        }
      }

#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
      auto Victims = Runtime->Transport.SelectEvictionSlots();
      if (!Victims.empty()) {
        std::sort(Victims.begin(), Victims.end());
        Victims.erase(std::unique(Victims.begin(), Victims.end()), Victims.end());
        auto& Lookup = *Thread->LookupCache;
        // The transport selected whole generations at a quiescent point.
        // Remove their current aliases before surrendering any table slots.
        {
          auto LookupLock = Lookup.AcquireWriteLock();
          fextl::vector<uint64_t> Addresses;
          fextl::vector<uint64_t> AffectedPageKeys;
          for (const uint64_t VictimSlot : Victims) {
            const auto SlotIt = Runtime->SlotReverseIndex.find(VictimSlot);
            if (SlotIt == Runtime->SlotReverseIndex.end()) {
              continue;
            }
            for (const uint64_t Address : SlotIt->second.Addresses) {
              const auto MappingIt = Lookup.Shared->BlockList.find(Address);
              if (MappingIt == Lookup.Shared->BlockList.end() || !MappingIt->second.WasmHandle) {
                continue;
              }
              const auto CurrentSlot = Manager.ResolveFunction(*MappingIt->second.WasmHandle);
              if (CurrentSlot && *CurrentSlot == VictimSlot) {
                Addresses.push_back(Address);
              }
            }
            for (const uint64_t CodePage : SlotIt->second.CodePages) {
              AffectedPageKeys.push_back(CodePage >> 12);
            }
            Runtime->SlotReverseIndex.erase(SlotIt);
          }
          std::sort(Addresses.begin(), Addresses.end());
          Addresses.erase(std::unique(Addresses.begin(), Addresses.end()), Addresses.end());
          for (const auto Address : Addresses) {
            Lookup.Shared->Erase(Address, LookupLock);
            Runtime->SingleStepBlocks.erase(Address);
          }
          if (!Addresses.empty() && !AffectedPageKeys.empty()) {
            std::sort(AffectedPageKeys.begin(), AffectedPageKeys.end());
            AffectedPageKeys.erase(std::unique(AffectedPageKeys.begin(), AffectedPageKeys.end()), AffectedPageKeys.end());
            auto& CodePages = Lookup.Shared->CodePages;
            for (const uint64_t PageKey : AffectedPageKeys) {
              const auto Page = CodePages.find(PageKey);
              if (Page == CodePages.end()) {
                continue;
              }
              std::erase_if(Page->second, [&](const auto Address) {
                return std::binary_search(Addresses.begin(), Addresses.end(), Address);
              });
              if (Page->second.empty()) {
                CodePages.erase(Page);
              }
            }
          }
        }
        CPU::RetireWasm64Slots(*Thread->CPUBackend, Victims);
      }
#endif

      const uint64_t GenBefore = UseSoftwareMTrack ? Frame->WasmAddressSpace->GetCodeWriteGeneration() : 0;

#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
      constexpr uint64_t PreIRJitAbiVersion = CPU::kWafexJitAbiVersion;
      const auto GuestArch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
      const bool IsNonX86Guest =
        GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::Arm32 ||
        GuestArch == FEXCore::GuestArch::RiscV64 || GuestArch == FEXCore::GuestArch::RiscV32;
      const uint32_t PreIRGuestArch =
        (static_cast<uint32_t>(GuestArch) << 1) | (Config.Is64BitMode ? 1u : 0u);
      const uint64_t PreIRModeFlags = (static_cast<uint64_t>(Config.Is64BitMode) << 0) |
                                      (static_cast<uint64_t>(UseSoftwareMTrack) << 1) |
                                      (static_cast<uint64_t>(Config.TSOEnabled) << 2) |
                                      (static_cast<uint64_t>(Config.VectorTSOEnabled) << 3) |
                                      (static_cast<uint64_t>(Config.MemcpySetTSOEnabled) << 4) |
                                      (static_cast<uint64_t>(Is64BitCode) << 5) |
                                      (static_cast<uint64_t>(IsNonX86Guest) << 6) |
                                      (static_cast<uint64_t>(GuestArch == FEXCore::GuestArch::Arm64) << 7);
      CPU::GuestPreIRRecord PreIRLookupRec {};
      bool HasPreIRKey = false;
      if (!SingleStep && Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] == 0) {
        uint8_t PrefixBytes[16] {};
        uint64_t PrefixFault = 0;
        if (CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestRIP, PrefixBytes, sizeof(PrefixBytes), &PrefixFault)) {
          const auto Key = CPU::ComputeGuestPreIRKey(
            PreIRGuestArch, PreIRJitAbiVersion, Is64BitCode, PreIRModeFlags, GuestRIP, PrefixBytes);
          PreIRLookupRec.KeyHi = Key.Hi;
          PreIRLookupRec.KeyLo = Key.Lo;
          PreIRLookupRec.GuestRIP = GuestRIP;
          HasPreIRKey = true;
          if (const auto NextGen = Manager.NextGenerationNumber(); NextGen.has_value()) {
            CPU::GuestPreIRRecord Peek = PreIRLookupRec;
            const uint64_t Token = Runtime->Transport.PeekGuestPreIR(Peek);
            if (Token != 0 && CPU::ValidateGuestPreIRSpan(GuestRIP, Peek.SpanLen)) {
              uint8_t StackSpanBuf[4096];
              fextl::vector<uint8_t> HeapSpanBuf;
              uint8_t* SpanPtr = StackSpanBuf;
              if (Peek.SpanLen > sizeof(StackSpanBuf)) {
                HeapSpanBuf.resize(Peek.SpanLen);
                SpanPtr = HeapSpanBuf.data();
              }
              uint64_t SpanFault = 0;
              if (CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestRIP, SpanPtr, Peek.SpanLen, &SpanFault)) {
                const auto SpanHash = CPU::ComputeGuestSpanHash128({SpanPtr, Peek.SpanLen});
                if (SpanHash.Hi == Peek.CodeHashHi && SpanHash.Lo == Peek.CodeHashLo) {
                  fextl::vector<uint64_t> SpanPages;
                  const uint64_t PageMask = static_cast<uint64_t>(FEXCore::Utils::FEX_PAGE_MASK);
                  const uint64_t FirstPage = GuestRIP & PageMask;
                  const uint64_t LastPage = (GuestRIP + Peek.SpanLen - 1) & PageMask;
                  SpanPages.reserve(static_cast<size_t>((LastPage - FirstPage) / FEXCore::Utils::FEX_PAGE_SIZE) + 1);
                  for (uint64_t P = FirstPage;; P += FEXCore::Utils::FEX_PAGE_SIZE) {
                    SpanPages.push_back(P);
                    if (P == LastPage) {
                      break;
                    }
                  }
                  const bool PagesOk = !UseSoftwareMTrack ||
                    Frame->WasmAddressSpace->MarkCodePagesAndCheckGeneration(SpanPages, GenBefore);
                  if (PagesOk) {
                    uint64_t BoundSlot = 0;
                    if (Runtime->Transport.BindGuestPreIR(*NextGen, Token, Peek.CodeHashLo, BoundSlot)) {
                      const CPU::CodeHandle Adopted = Manager.AdoptExternalSlot(*NextGen, BoundSlot);
                      if (Adopted.Valid()) {
                        CPU::RegisterWasm64AdoptedSlot(*Thread->CPUBackend, BoundSlot, Adopted);
                        const uint64_t EntryKey = FEX::HLE::WafexCodeCacheKey(Frame, Config.Is64BitMode, GuestRIP);
                        const fextl::vector<uint64_t> CacheEntryPoints {EntryKey};
                        for (uint64_t CodePage : SpanPages) {
                          (void)Thread->LookupCache->AddBlockExecutableRange(
                            Thread, CacheEntryPoints, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
                        }
                        Thread->LookupCache->AddWasmBlockMapping(Thread, EntryKey, SpanPages, Adopted);
                        auto& SlotInfo = Runtime->SlotReverseIndex[BoundSlot];
                        SlotInfo.CodePages.assign(SpanPages.begin(), SpanPages.end());
                        SlotInfo.Addresses.push_back(EntryKey);
                        Runtime->SingleStepBlocks.erase(EntryKey);
                        return Adopted;
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
#endif

      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, GuestRIP, MaxInst);
      auto Result = CompileCode(Thread, GuestRIP, MaxInst);
      if (Result.CompiledCode.WasmStatus != CPU::WasmArtifactStatus::Ready) {
        char Buf[192];
        const int Len = std::snprintf(
          Buf, sizeof(Buf),
          "[fex-compile-fail] stage=CompileWasmBlock rip=0x%llx cs_idx=0x%x is64=%u wasm_status=%u\n",
          static_cast<unsigned long long>(GuestRIP),
          static_cast<unsigned>(Frame->State.cs_idx),
          Is64BitCode ? 1u : 0u,
          static_cast<unsigned>(Result.CompiledCode.WasmStatus));
        if (Len > 0) {
          const size_t Clamped = static_cast<size_t>(Len > 191 ? 191 : Len);
          const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
          (void)Ignored;
        }
        return std::nullopt;
      }
      auto Entry = Result.CompiledCode.WasmEntrypoints.find(GuestRIP);
      if (Entry == Result.CompiledCode.WasmEntrypoints.end() || !Manager.ResolveFunction(Entry->second)) {
        char Buf[192];
        const int Len = std::snprintf(
          Buf, sizeof(Buf),
          "[fex-compile-fail] stage=CompileWasmBlock rip=0x%llx cs_idx=0x%x is64=%u reason=missing_entrypoint wasm_status=%u\n",
          static_cast<unsigned long long>(GuestRIP),
          static_cast<unsigned>(Frame->State.cs_idx),
          Is64BitCode ? 1u : 0u,
          static_cast<unsigned>(Result.CompiledCode.WasmStatus));
        if (Len > 0) {
          const size_t Clamped = static_cast<size_t>(Len > 191 ? 191 : Len);
          const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
          (void)Ignored;
        }
        return std::nullopt;
      }

      fextl::vector<uint64_t> CodePages;
      const auto* BlockInfo = Result.NeedsAddGuestCodeRanges ? Thread->FrontendDecoder->GetDecodedBlockInfo() : nullptr;
      if (BlockInfo != nullptr) {
        CodePages.assign(BlockInfo->CodePages.begin(), BlockInfo->CodePages.end());
      }
      const auto ExtraCodePages = CPU::TakeWasm64ExtraCodePages(*Thread->CPUBackend);
      for (const uint64_t ExtraPage : ExtraCodePages) {
        if (std::find(CodePages.begin(), CodePages.end(), ExtraPage) == CodePages.end()) {
          CodePages.push_back(ExtraPage);
        }
      }

      if (UseSoftwareMTrack && !CodePages.empty()) {
        if (!Frame->WasmAddressSpace->MarkCodePagesAndCheckGeneration(CodePages, GenBefore)) {
          // A concurrent SMC write or mapping change raced with compilation.
          // Retire the stale compiled code and retry against the updated bytes.
          fextl::vector<uint64_t> StaleSlots;
          fextl::vector<CPU::CodeHandle> StaleHandles;
          for (const auto& [Address, Handle] : Result.CompiledCode.WasmEntrypoints) {
            (void)Address;
            if (const auto Slot = Manager.ResolveFunction(Handle)) {
              StaleSlots.push_back(*Slot);
            }
            StaleHandles.push_back(Handle);
          }
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
          std::sort(StaleSlots.begin(), StaleSlots.end());
          StaleSlots.erase(std::unique(StaleSlots.begin(), StaleSlots.end()), StaleSlots.end());
          if (!StaleSlots.empty()) {
            CPU::RetireWasm64Slots(*Thread->CPUBackend, StaleSlots);
          }
#else
          if (!StaleHandles.empty()) {
            Manager.DestroyFunctions(StaleHandles);
            (void)Manager.Flush();
          }
#endif
          if (Attempt + 1 < MaxMTrackCompileAttempts) {
            continue;
          }
          {
            char Buf[192];
            const int Len = std::snprintf(
              Buf, sizeof(Buf),
              "[fex-compile-fail] stage=CompileWasmBlock rip=0x%llx cs_idx=0x%x is64=%u reason=mtrack_mark_failed attempts=%u pages=%zu\n",
              static_cast<unsigned long long>(GuestRIP),
              static_cast<unsigned>(Frame->State.cs_idx),
              Is64BitCode ? 1u : 0u,
              static_cast<unsigned>(Attempt + 1),
              CodePages.size());
            if (Len > 0) {
              const size_t Clamped = static_cast<size_t>(Len > 191 ? 191 : Len);
              const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
              (void)Ignored;
            }
          }
          return std::nullopt;
        }
      }

      if (BlockInfo != nullptr) {
        fextl::vector<uint64_t> CacheEntryPoints;
        CacheEntryPoints.reserve(BlockInfo->EntryPoints.size());
        for (const uint64_t EntryPoint : BlockInfo->EntryPoints) {
          CacheEntryPoints.push_back(FEX::HLE::WafexCodeCacheKey(Frame, Config.Is64BitMode, EntryPoint));
        }
        for (auto CodePage : CodePages) {
          (void)Thread->LookupCache->AddBlockExecutableRange(Thread, CacheEntryPoints, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
        }
      }
      for (const auto& [Address, Handle] : Result.CompiledCode.WasmEntrypoints) {
        const auto Slot = Manager.ResolveFunction(Handle);
        if (!Slot.has_value()) {
          ERROR_AND_DIE_FMT("Unpublished Wasm code entrypoint");
        }
        const uint64_t EntryKey = FEX::HLE::WafexCodeCacheKey(Frame, Config.Is64BitMode, Address);
        Thread->LookupCache->AddWasmBlockMapping(Thread, EntryKey, CodePages, Handle);
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
        auto& SlotInfo = Runtime->SlotReverseIndex[*Slot];
        if (SlotInfo.Addresses.empty() && !CodePages.empty()) {
          SlotInfo.CodePages.assign(CodePages.begin(), CodePages.end());
        }
        SlotInfo.Addresses.push_back(EntryKey);
#endif
        if (SingleStep) {
          Runtime->SingleStepBlocks.insert_or_assign(EntryKey, Handle.Id());
        } else {
          Runtime->SingleStepBlocks.erase(EntryKey);
        }
      }
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
      if (HasPreIRKey && !SingleStep && BlockInfo != nullptr && !BlockInfo->Blocks.empty() &&
          Result.CompiledCode.WasmEntrypoints.size() == 1 &&
          Runtime->Transport.HasGeneration()) {
        uint64_t BlockStart = UINT64_MAX;
        uint64_t BlockEnd = 0;
        bool RangeOk = true;
        for (const auto& B : BlockInfo->Blocks) {
          if (B.Size == 0 || B.Entry > UINT64_MAX - B.Size) {
            RangeOk = false;
            break;
          }
          BlockStart = std::min(BlockStart, B.Entry);
          BlockEnd = std::max(BlockEnd, B.Entry + B.Size);
        }
        if (RangeOk && BlockStart == GuestRIP && BlockEnd > BlockStart) {
          const uint64_t RawSpanLen = BlockEnd - BlockStart;
          const uint64_t PageMask = static_cast<uint64_t>(FEXCore::Utils::FEX_PAGE_MASK);
          const uint64_t FirstPage = GuestRIP & PageMask;
          const uint64_t LastPage = (BlockEnd - 1) & PageMask;
          bool ExtraPagesCovered = true;
          for (uint64_t ExtraPage : ExtraCodePages) {
            const uint64_t AlignedExtra = ExtraPage & PageMask;
            if (AlignedExtra < FirstPage || AlignedExtra > LastPage) {
              ExtraPagesCovered = false;
              break;
            }
          }
          if (ExtraPagesCovered && RawSpanLen <= CPU::kGuestPreIRMaxSpan &&
              CPU::ValidateGuestPreIRSpan(GuestRIP, static_cast<uint32_t>(RawSpanLen))) {
            uint8_t StackSpanBuf[4096];
            fextl::vector<uint8_t> HeapSpanBuf;
            uint8_t* SpanPtr = StackSpanBuf;
            const size_t SpanLen = static_cast<size_t>(RawSpanLen);
            if (SpanLen > sizeof(StackSpanBuf)) {
              HeapSpanBuf.resize(SpanLen);
              SpanPtr = HeapSpanBuf.data();
            }
            uint64_t SpanFault = 0;
            if (CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestRIP, SpanPtr, SpanLen, &SpanFault)) {
              const auto SpanHash = CPU::ComputeGuestSpanHash128({SpanPtr, SpanLen});
              CPU::GuestPreIRRecord Rec = PreIRLookupRec;
              Rec.SpanLen = static_cast<uint32_t>(RawSpanLen);
              Rec.Flags = 0;
              Rec.CodeHashHi = SpanHash.Hi;
              Rec.CodeHashLo = SpanHash.Lo;
              (void)Runtime->Transport.RecordGuestPreIR(Runtime->Transport.LastGeneration(), Rec);
            }
          }
        }
      }
#endif

      if (UseSoftwareMTrack && !CodePages.empty() &&
          Frame->WasmAddressSpace->GetCodeWriteGeneration() != GenBefore) {
        // Defer invalidation until after releasing shared_lock(CodeInvalidationMutex)
        // so InvalidateGuestCodeRange can take unique_lock without self-deadlocking.
        RetryInvalidatePages = std::move(CodePages);
      } else {
        return Entry->second;
      }
    }

    if (!RetryInvalidatePages.empty() && SyscallHandler != nullptr) {
      for (const uint64_t CodePage : RetryInvalidatePages) {
        SyscallHandler->InvalidateGuestCodeRange(Thread, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
      }
    }
  }
  {
    char Buf[192];
    const int Len = std::snprintf(
      Buf, sizeof(Buf),
      "[fex-compile-fail] stage=CompileWasmBlock rip=0x%llx cs_idx=0x%x is64=%u reason=mtrack_gen_retry_exhausted attempts=%u\n",
      static_cast<unsigned long long>(GuestRIP),
      static_cast<unsigned>(Frame->State.cs_idx),
      Is64BitCode ? 1u : 0u,
      static_cast<unsigned>(MaxMTrackCompileAttempts));
    if (Len > 0) {
      const size_t Clamped = static_cast<size_t>(Len > 191 ? 191 : Len);
      const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
      (void)Ignored;
    }
  }
  return std::nullopt;
}
} // namespace FEXCore::Context

extern "C" FEX_DEFAULT_VISIBILITY void WafexDestroyWorkerCodeCache() noexcept {
  FEXCore::Context::DestroyCurrentWasmWorkerCodeCache();
}

namespace FEXCore::CPU {
bool ResetWasmGeneratedCodeAfterFork(Core::InternalThreadState* Thread) {
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  if (!Thread || !Thread->CTX) {
    return false;
  }
  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX);
  return FEXCore::Context::ResetWasmGeneratedCodeAfterFork(*Context, Thread);
#else
  (void)Thread;
  return true;
#endif
}

bool ResetWasmGeneratedCodeForExec(Core::InternalThreadState* Thread, bool PreserveCodeCache) {
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  if (!Thread || !Thread->CTX) {
    return false;
  }
  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX);
  return FEXCore::Context::ResetWasmGeneratedCodeForExec(*Context, Thread, PreserveCodeCache);
#else
  (void)Thread;
  (void)PreserveCodeCache;
  return true;
#endif
}
} // namespace FEXCore::CPU
#endif
