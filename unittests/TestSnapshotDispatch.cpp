// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/ExternalDispatchBridge.h"
#include "Interface/Core/TailCache.h"
#include "Runtime/SnapshotFrame.h"
#include <wafex/WafexExternalMMMTrack.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

namespace {
enum class BlockMode {
  Sequential,
  TightLoop,
  RoundTrip,
};

struct Harness {
  struct Entry {
    uint64_t PC {};
    uint64_t Handle {};
    uint64_t Slot {};
    unsigned Count {};
    bool Valid {};
  };

  alignas(4096) std::array<uint8_t, 4096> Code {};
  alignas(4096) std::array<uint8_t, 4096> CodeSecond {};
  uint64_t SecondPageBase {};
  BlockMode Mode {BlockMode::Sequential};
  uint32_t IRQ {};
  uint32_t IRQDuringInstall {};
  uint32_t IRQAfterBlock {};
  uint32_t CurrentCount {};
  uint32_t Installs {};
  uint32_t Releases {};
  uint32_t Executions {};
  std::array<uint32_t, 64> Limits {};
  std::array<Entry, 64> Entries {};
  FEXCore::CPU::WasmTailCache DirectTailCache {};
  uint64_t NextHandle {1000};
  uint64_t NextSlot {700};
  uint64_t ReuseNextSlot {};
  uint64_t DirectNextPC {};
  uint32_t PersistentLookups {};
  uint32_t PersistentInstalls {};
  uint32_t TransientInstalls {};
  uint32_t PersistentReleases {};
  uint32_t CacheInsertions {};
  uint32_t DirectCacheHits {};
  uint32_t StaleSlotJumps {};
  uint32_t Flushes {};
  uint32_t FlushesAtExecution {};
  uint32_t Binds {};
  uint32_t Syncs {};
  uint32_t SyncFlagsNext {};
  uint32_t OrderBOnInstall {};
  uint32_t DirectLoop {};
  uint32_t CodeWritable {};
  uint32_t CodeSecondWritable {};
  uint32_t OversizedSlot {};
  uint32_t PendingInvalidation {};
  uint32_t MTrackInvalidateAfterExecution {};
  uint32_t NeedSecondPage {};
  uint32_t SecondPageMissing {};
  uint32_t CompileCalls {};
  uint32_t MTrackBegins {};
  uint32_t MTrackAfterFetch {};
  uint32_t MTrackAfterCompile {};
  uint32_t MTrackBeforeEntry {};
  uint32_t MTrackRetryAfterCompile {};
  uint32_t MTrackPrepareFailures {};
  uint32_t MTrackPostCompilePrepareFailures {};
  uint32_t MTrackInstallFailures {};
  uint32_t MTrackStage2 {};
  uint32_t MTrackMixedSpan {};
  uint32_t MTrackPrefetchBytes {};
  uint32_t MTrackFirstPrefetchBytes {};
  std::array<uint32_t, 64> CompileLimits {};
  uint32_t CompileFailuresConfigured {};
  uint32_t PrepareAttempts {};
  uint32_t PreparedCalls {};
  uint32_t CodeGeneration {1};
  uint32_t EvictionCount {};
  uint32_t PersistentInstallAttempts {};
  uint32_t ForceSingleStep {};
  uint32_t ReleaseAllCalls {};
  uint32_t ActiveSlots {};
  std::array<uint32_t, 64> PreparedGuestBytes {};
  std::array<uint32_t, 64> PreparedBlockCounts {};
  std::array<uint32_t, 64> PreparedPageCounts {};
  std::array<uint32_t, 64> PrepareAttemptDecodedCounts {};
  uint32_t LastInstalledWasmLength {};
  uint32_t LastInstalledGuestByte {};
  std::array<char, 2048> Trace {};
  uint32_t TraceLength {};
  WafexPersistentDispatchStats Stats {};
};

Harness* ActiveHarness {};

void Check(bool Condition, const char* Expression, int Line) {
  if (!Condition) {
    std::fprintf(stderr, "TestSnapshotDispatch:%d: check failed: %s\n", Line, Expression);
    std::abort();
  }
}

#define CHECK(Expression) Check((Expression), #Expression, __LINE__)

void Note(Harness& H, char Event) {
  CHECK(H.TraceLength < H.Trace.size());
  H.Trace[H.TraceLength++] = Event;
}

uint64_t ExecuteBlock(uint64_t FrameAddress) {
  auto* Frame = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(FrameAddress));
  uint64_t RIP {};
  std::memcpy(&RIP, Frame + SnapshotRip, sizeof(RIP));
  if (ActiveHarness->Mode == BlockMode::Sequential) {
    RIP += ActiveHarness->CurrentCount;
    std::memcpy(Frame + SnapshotRip, &RIP, sizeof(RIP));
  }
  if (ActiveHarness->MTrackStage2 != 0u) {
    const uint32_t Completed = ActiveHarness->CurrentCount;
    std::memcpy(Frame + SnapshotCompleted, &Completed, sizeof(Completed));
  }
  const uint32_t Remaining = 0;
  std::memcpy(Frame + SnapshotBudget, &Remaining, sizeof(Remaining));
  ++ActiveHarness->Executions;
  if (ActiveHarness->IRQAfterBlock == ActiveHarness->Executions) {
    ActiveHarness->IRQ = 1;
  }
  return 0;
}

WafexPage Resolve(void* Opaque, uint64_t Address, WafexAccess Access, uint64_t, unsigned) {
  auto* H = static_cast<Harness*>(Opaque);
  if (Access != WafexExecute) return {};
  const uint64_t PageBase = Address & ~UINT64_C(4095);
  const bool Second = H->SecondPageBase && PageBase == H->SecondPageBase;
  if (Second && H->SecondPageMissing) return {};
  return {.base = Second ? H->CodeSecond.data() : H->Code.data(),
          .present = 1,
          .writable = Second ? H->CodeSecondWritable : H->CodeWritable};
}

WafexInstallStatus Install(uint64_t, const unsigned char*, unsigned, unsigned Limit,
                           WafexInstallation* Result) {
  CHECK(ActiveHarness != nullptr);
  CHECK(ActiveHarness->Installs < ActiveHarness->Limits.size());
  ActiveHarness->Limits[ActiveHarness->Installs++] = Limit;
  ActiveHarness->CurrentCount = ActiveHarness->Mode == BlockMode::TightLoop ? 1 : Limit;
  Result->block = ExecuteBlock;
  Result->count = ActiveHarness->CurrentCount;
  if (ActiveHarness->IRQDuringInstall) ActiveHarness->IRQ = 1;
  return WafexInstalled;
}

int PrepareBlock(void* Opaque, uint64_t GuestPC, unsigned SourceLength,
                 uint32_t DecodedCount, uint32_t WritableHint) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  Note(*H, 'P');
  CHECK(H->PrepareAttempts < H->PrepareAttemptDecodedCounts.size());
  H->PrepareAttemptDecodedCounts[H->PrepareAttempts++] = DecodedCount;
  if (DecodedCount == 0u && H->MTrackPrepareFailures != 0u) {
    --H->MTrackPrepareFailures;
    return 0;
  }
  if (DecodedCount != 0u && H->MTrackPostCompilePrepareFailures != 0u) {
    --H->MTrackPostCompilePrepareFailures;
    return 0;
  }
  if (H->PreparedCalls >= H->PreparedGuestBytes.size() ||
      SourceLength == 0 || WritableHint > 1)
    return 0;
  const uint64_t LastAddress = GuestPC + SourceLength - 1;
  const uint64_t FirstPage = GuestPC & ~UINT64_C(4095);
  const uint64_t LastPage = LastAddress & ~UINT64_C(4095);
  const unsigned PageCount = LastPage == FirstPage ? 1 : 2;
  if (PageCount > WAFEX_PERSISTENT_MAX_PAGES) return 0;
  for (unsigned I = 0; I < PageCount; ++I) {
    const uint64_t PageBase = FirstPage + (uint64_t{I} << 12);
    const bool Second = H->SecondPageBase && PageBase == H->SecondPageBase;
    const uint32_t PageWritable = Second ? H->CodeSecondWritable : H->CodeWritable;
    if ((PageBase & 4095) || (PageWritable && !WritableHint)) return 0;
  }
  const uint32_t Index = H->PreparedCalls++;
  H->PreparedGuestBytes[Index] = SourceLength;
  H->PreparedBlockCounts[Index] = DecodedCount;
  H->PreparedPageCounts[Index] = PageCount;
  return 1;
}

int CompileSnapshot(void* Opaque, uint64_t GuestPC, const unsigned char* GuestBytes,
                    unsigned GuestLength, unsigned* OutDecodedCount,
                    unsigned char* WasmBytes, unsigned WasmCapacity,
                    unsigned Limit) {
  auto* H = static_cast<Harness*>(Opaque);
  Note(*H, 'C');
  ++H->CompileCalls;
  H->CompileLimits[H->CompileCalls - 1] = Limit;
  if (!GuestBytes || !WasmBytes || !OutDecodedCount || WasmCapacity < 8 ||
      GuestLength == 0 || Limit == 0)
    return WafexSnapshotCompileError;
  *OutDecodedCount = 0;
  if (H->CompileFailuresConfigured) return WafexSnapshotCompileError;
  if (H->NeedSecondPage && GuestLength == 1)
    return WafexSnapshotCompileNeedPage;
  if (H->NeedSecondPage && ((GuestPC & 4095) + GuestLength > 4096) &&
      Limit != 1)
    return WafexSnapshotCompileError;
  const unsigned Count = H->DirectLoop ? 1 : Limit;
  const unsigned Span = H->NeedSecondPage ? 2 : Count;
  if (Count == 0 || Count > Limit || Span > GuestLength || Span > 480)
    return WafexSnapshotCompileError;
  // Minimal module header sentinel: install_block must never see guest bytes.
  WasmBytes[0] = 0;
  WasmBytes[1] = 0x61;
  WasmBytes[2] = 0x73;
  WasmBytes[3] = 0x6d;
  WasmBytes[4] = static_cast<unsigned char>(Count);
  WasmBytes[5] = 0;
  WasmBytes[6] = 0;
  WasmBytes[7] = 0;
  *OutDecodedCount = Count;
  H->CurrentCount = Count;
  return 8;
}

void Release() {
  CHECK(ActiveHarness != nullptr);
  ++ActiveHarness->Releases;
}

uint64_t ExecutePersistentBlock(uint64_t FrameAddress) {
  auto* Frame = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(FrameAddress));
  ActiveHarness->FlushesAtExecution = ActiveHarness->Flushes;
  if (ActiveHarness->DirectLoop) {
    for (;;) {
      uint32_t Remaining {};
      std::memcpy(&Remaining, Frame + SnapshotBudget, sizeof(Remaining));
      if (!Remaining) break;
      ++ActiveHarness->Executions;
      if (ActiveHarness->IRQAfterBlock == ActiveHarness->Executions)
        ActiveHarness->IRQ = 1;
      if (ActiveHarness->MTrackInvalidateAfterExecution != 0u &&
          ActiveHarness->MTrackInvalidateAfterExecution == ActiveHarness->Executions) {
        // Model kwfex_code_write_begin_v1 synchronously advancing the epoch
        // while a Stage 2 tail edge is warm. The next lookup must reject the
        // old edge before it can jump into a retired slot.
        ActiveHarness->PendingInvalidation = 1;
        ActiveHarness->MTrackInvalidateAfterExecution = 0;
        FEXCore::CPU::WafexBumpTailCacheEpoch();
      }
      --Remaining;
      std::memcpy(Frame + SnapshotBudget, &Remaining, sizeof(Remaining));
      if (!Remaining) break;

      uint64_t RIP {};
      std::memcpy(&RIP, Frame + SnapshotRip, sizeof(RIP));
      if (ActiveHarness->DirectNextPC) {
        RIP = ActiveHarness->DirectNextPC;
        ActiveHarness->DirectNextPC = 0;
        std::memcpy(Frame + SnapshotRip, &RIP, sizeof(RIP));
      }
      const uint64_t Epoch = FEXCore::CPU::GlobalWasmTailCacheEpoch.load(
          std::memory_order_acquire);
      uint64_t Slot = ActiveHarness->DirectTailCache.Lookup(RIP, Epoch);
      if (Slot) {
        bool Live = false;
        for (const auto& Entry : ActiveHarness->Entries)
          Live |= Entry.Valid && Entry.Slot == Slot;
        if (!Live) {
          ++ActiveHarness->StaleSlotJumps;
          break;
        }
        ++ActiveHarness->DirectCacheHits;
        continue;
      }
      Slot = WafexResolveExternalTailTarget(FrameAddress);
      if (!Slot) break;
    }
    return 0;
  }

  uint64_t RIP {};
  std::memcpy(&RIP, Frame + SnapshotRip, sizeof(RIP));
  if (ActiveHarness->Mode == BlockMode::Sequential) {
    RIP += ActiveHarness->CurrentCount;
    std::memcpy(Frame + SnapshotRip, &RIP, sizeof(RIP));
  }
  if (ActiveHarness->MTrackStage2 != 0u) {
    const uint32_t Completed = ActiveHarness->CurrentCount;
    std::memcpy(Frame + SnapshotCompleted, &Completed, sizeof(Completed));
  }
  const uint32_t Remaining = 0;
  std::memcpy(Frame + SnapshotBudget, &Remaining, sizeof(Remaining));
  ++ActiveHarness->Executions;
  if (ActiveHarness->IRQAfterBlock == ActiveHarness->Executions)
    ActiveHarness->IRQ = 1;
  return 0;
}

int PersistentLookup(void* Opaque, uint64_t GuestPC, unsigned Limit,
                     uint64_t* OutHandle, uint64_t* OutSlot,
                     WafexSnapshotBlock* OutFunction, unsigned* OutCount,
                     unsigned* OutWritable) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  Note(*H, 'L');
  ++H->PersistentLookups;
  for (const auto& Entry : H->Entries) {
    if (!Entry.Valid || Entry.PC != GuestPC || Entry.Count > Limit) continue;
    *OutHandle = Entry.Handle;
    *OutSlot = Entry.Slot;
    *OutFunction = ExecutePersistentBlock;
    *OutCount = Entry.Count;
    *OutWritable = 0;
    H->CurrentCount = Entry.Count;
    return WafexPersistentBlockReady;
  }
  *OutHandle = *OutSlot = 0;
  *OutFunction = nullptr;
  *OutCount = *OutWritable = 0;
  return WafexPersistentBlockMiss;
}

int PersistentInstall(void* Opaque, uint64_t GuestPC,
                      const unsigned char* WasmBytes, unsigned WasmLength,
                      unsigned Limit,
                      unsigned Writable, uint64_t* OutHandle,
                      uint64_t* OutSlot, WafexSnapshotBlock* OutFunction,
                      unsigned* OutCount, unsigned* OutPersistent) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  Note(*H, 'I');
  ++H->PersistentInstallAttempts;
  if (H->IRQDuringInstall) H->IRQ = 1;
  if (H->MTrackInstallFailures != 0u) {
    --H->MTrackInstallFailures;
    return WafexPersistentBlockError;
  }
  if (!WasmBytes || WasmLength != 8 || WasmBytes[0] != 0 ||
      WasmBytes[1] != 0x61 || WasmBytes[2] != 0x73 || WasmBytes[3] != 0x6d)
    return WafexPersistentBlockError;
  H->LastInstalledWasmLength = WasmLength;
  H->LastInstalledGuestByte = WasmBytes[4];
  const unsigned Count = H->CurrentCount;
  if (!Count || Count > Limit) return WafexPersistentBlockError;
  const uint64_t Handle = ++H->NextHandle;
  const uint64_t Slot = H->OversizedSlot ? 0x100000000ULL :
      (H->ReuseNextSlot ? H->ReuseNextSlot : ++H->NextSlot);
  H->ReuseNextSlot = 0;
  *OutHandle = Handle;
  *OutFunction = ExecutePersistentBlock;
  *OutCount = Count;
  H->CurrentCount = Count;
  if (Writable || H->ForceSingleStep) {
    ++H->TransientInstalls;
    ++H->ActiveSlots;
    *OutSlot = 0;
    *OutPersistent = 0;
    H->ForceSingleStep = 0;
    return WafexPersistentBlockReady;
  }
  for (auto& Entry : H->Entries) {
    if (Entry.Valid) continue;
    Entry = {.PC = GuestPC, .Handle = Handle, .Slot = Slot,
             .Count = Count, .Valid = true};
    ++H->PersistentInstalls;
    ++H->ActiveSlots;
    if (H->OrderBOnInstall) {
      H->OrderBOnInstall = 0;
      H->PendingInvalidation = 1;
      H->SyncFlagsNext = WafexPersistentNeedDataCacheFlush;
    }
    *OutSlot = Slot;
    *OutPersistent = 1;
    return WafexPersistentBlockReady;
  }
  return WafexPersistentBlockError;
}

void PersistentRelease(void* Opaque, uint64_t, uint64_t) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  ++H->PersistentReleases;
  if (H->ActiveSlots) --H->ActiveSlots;
}

int PersistentReleaseAll(void* Opaque) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  ++H->ReleaseAllCalls;
  for (auto& Entry : H->Entries) Entry.Valid = false;
  H->ActiveSlots = 0;
  return 1;
}

static_assert(std::is_same_v<decltype(&PersistentLookup),
                             WafexPersistentLookupBlockFn>);
static_assert(std::is_same_v<decltype(&PersistentInstall),
                             WafexPersistentInstallBlockFn>);
static_assert(std::is_same_v<decltype(&PrepareBlock),
                             WafexPersistentPrepareBlockFn>);
static_assert(std::is_same_v<decltype(&CompileSnapshot),
                             WafexPersistentCompileSnapshotFn>);

int SyncInvalidation(void* Opaque, uint64_t* OutEpoch,
                     uint32_t* OutFlags) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  ++H->Syncs;
  *OutFlags = H->SyncFlagsNext;
  H->SyncFlagsNext = 0;
  if (H->PendingInvalidation) {
    H->PendingInvalidation = 0;
    ++H->CodeGeneration;
    for (auto& Entry : H->Entries) {
      if (Entry.Valid && H->ActiveSlots) --H->ActiveSlots;
      Entry.Valid = false;
    }
    FEXCore::CPU::WafexBumpTailCacheEpoch();
  }
  *OutEpoch = FEXCore::CPU::GlobalWasmTailCacheEpoch.load(
      std::memory_order_acquire);
  return 1;
}

uint64_t TakeEvictions(void* Opaque) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  const uint64_t Evictions = H->EvictionCount;
  H->EvictionCount = 0;
  return Evictions;
}

void FlushDataCache(void* Opaque) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  ++H->Flushes;
  H->ForceSingleStep = 1;
}

int BindDirectChaining(void* Opaque, void*, uint64_t) noexcept {
  ++static_cast<Harness*>(Opaque)->Binds;
  return 1;
}

int BindTailSource(void* Opaque, uint64_t Handle, uint64_t Slot,
                   uint32_t ExitSlot) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  if (ExitSlot != WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT) return 0;
  for (const auto& Entry : H->Entries)
    if (Entry.Valid && Entry.Handle == Handle && Entry.Slot == Slot) return 1;
  return 0;
}

void ClearTailSource(void*) noexcept {}

void CacheDirectTarget(void* Opaque, uint64_t GuestPC, uint64_t Handle,
                       uint64_t TableSlot, uint64_t EpochBefore,
                       uint64_t EpochAfter) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  bool Live = false;
  for (const auto& Entry : H->Entries)
    Live |= Entry.Valid && Entry.Handle == Handle && Entry.Slot == TableSlot;
  if (!Live) return;
  H->DirectTailCache.Insert(GuestPC, TableSlot, EpochBefore, EpochAfter);
  ++H->CacheInsertions;
}

WafexPersistentDispatchHooks MakePersistentHooks(
    Harness& H, uint32_t Direct = 0u, bool TailSourceHooks = false) {
  return {
    .version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION,
    .struct_size = sizeof(WafexPersistentDispatchHooks),
    .opaque = &H,
    .prepare_block = PrepareBlock,
    .compile_snapshot = CompileSnapshot,
    .lookup_block = PersistentLookup,
    .install_block = PersistentInstall,
    .release_block = PersistentRelease,
    .release_all = PersistentReleaseAll,
    .sync_invalidation = SyncInvalidation,
    .on_data_cache_flush = FlushDataCache,
    .take_evictions = TakeEvictions,
    .bind_direct_chaining = BindDirectChaining,
    .cache_direct_target = CacheDirectTarget,
    .enable_direct_chaining = Direct,
    .stats = &H.Stats,
    .bind_tail_source = TailSourceHooks ? BindTailSource : nullptr,
    .clear_tail_source = TailSourceHooks ? ClearTailSource : nullptr,
  };
}

int MTrackBegin(void* Opaque, uint64_t, unsigned MaximumInstructionBytes) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  ++H->MTrackBegins;
  H->MTrackPrefetchBytes = MaximumInstructionBytes;
  if (H->MTrackBegins == 1u)
    H->MTrackFirstPrefetchBytes = MaximumInstructionBytes;
  if (H->MTrackStage2 != 0u) {
    if (MaximumInstructionBytes == 0u ||
        MaximumInstructionBytes > WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES)
      return WAFEX_MTRACK_DISPATCH_ERROR;
    return H->MTrackMixedSpan != 0u
        ? WAFEX_MTRACK_DISPATCH_TRANSIENT
        : WAFEX_MTRACK_DISPATCH_GUARDED;
  }
  return MaximumInstructionBytes == 15u ? WAFEX_MTRACK_DISPATCH_GUARDED
                                        : WAFEX_MTRACK_DISPATCH_ERROR;
}

int MTrackValidate(void* Opaque, uint64_t, uint32_t Phase) noexcept {
  auto* H = static_cast<Harness*>(Opaque);
  switch (Phase) {
    case WAFEX_MTRACK_VALIDATE_AFTER_FETCH:
      ++H->MTrackAfterFetch;
      break;
    case WAFEX_MTRACK_VALIDATE_AFTER_COMPILE:
      ++H->MTrackAfterCompile;
      if (H->MTrackRetryAfterCompile != 0u) {
        --H->MTrackRetryAfterCompile;
        return WAFEX_MTRACK_DISPATCH_RETRY;
      }
      break;
    case WAFEX_MTRACK_VALIDATE_BEFORE_ENTRY:
      ++H->MTrackBeforeEntry;
      break;
    default:
      return WAFEX_MTRACK_DISPATCH_ERROR;
  }
  return WAFEX_MTRACK_DISPATCH_GUARDED;
}

WafexSnapshotDispatchHooks MakeMTrackHooks() {
  return {
    .hooks_size = WAFEX_SNAPSHOT_DISPATCH_MTRACK_V1_SIZE,
    .reserved = 0,
    .mtrack_begin = MTrackBegin,
    .mtrack_validate = MTrackValidate,
  };
}

WafexSnapshotDispatchHooks MakeWatchedPCHooks(
    WafexExternalMMWatchedPCCountsV1& Counts) {
  return {
    .hooks_size = WAFEX_SNAPSHOT_DISPATCH_WATCHED_PC_COUNTERS_SIZE,
    .reserved = 0,
    .watched_pc_counts = &Counts,
  };
}

WafexRun MakeRun(Harness& H, uint64_t Budget, uint64_t GPR[16], uint64_t XMM[16][2],
                 WafexX87& X87, uint64_t RIP, uint64_t Flags) {
  return {
    .gpr = GPR,
    .xmm = XMM,
    .pc = RIP,
    .flags = Flags,
    .budget = Budget,
    .retired = 0,
    .fs_base = 0x123456789abcdef0ULL,
    .gs_base = 0xfedcba9876543210ULL,
    .mxcsr = 0x1f80,
    .x87 = X87,
    .irq = &H.IRQ,
    .opaque = &H,
    .resolve = Resolve,
    .install = Install,
    .release = Release,
  };
}

void TestExactBudgetBoundaries() {
  constexpr uint64_t StartRIP = 0x400000;
  constexpr uint64_t Budgets[] {1, 3, 32, 1000};
  for (const uint64_t Budget : Budgets) {
    Harness H {};
    ActiveHarness = &H;
    H.Mode = BlockMode::Sequential;
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};
    WafexRun Run = MakeRun(H, Budget, GPR, XMM, X87, StartRIP, 0x202);

    CHECK(WafexDispatchSnapshots(&Run) == WafexSlice);
    CHECK(Run.budget == 0);
    CHECK(Run.retired == Budget);
    CHECK(Run.pc == StartRIP + Budget);
    CHECK(H.Installs == (Budget + 31) / 32);
    CHECK(H.Releases == H.Installs);
    for (uint32_t I = 0; I < H.Installs; ++I) {
      CHECK(H.Limits[I] > 0 && H.Limits[I] <= 32);
    }
    CHECK(H.Limits[0] == (Budget < 32 ? Budget : 32));
    if (Budget == 1000) CHECK(H.Limits[H.Installs - 1] == 8);
  }
  ActiveHarness = nullptr;
}

void TestTightLoopIRQPreemption() {
  constexpr uint64_t StartRIP = 0x401000;
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::TightLoop;
  H.IRQAfterBlock = 1;
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1000, GPR, XMM, X87, StartRIP, 0x202);

  CHECK(WafexDispatchSnapshots(&Run) == WafexInterrupted);
  CHECK(H.Executions == 1);
  CHECK(H.Installs == 1);
  CHECK(H.Releases == 1);
  CHECK(Run.pc == StartRIP);
  CHECK(Run.retired == 1);
  CHECK(Run.budget == 999);
  ActiveHarness = nullptr;
}

void TestPendingIRQWinsEmptySlice() {
  Harness H {};
  ActiveHarness = &H;
  H.IRQ = 1;
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 0, GPR, XMM, X87, 0x402000, 0x202);

  CHECK(WafexDispatchSnapshots(&Run) == WafexInterrupted);
  CHECK(H.Installs == 0 && H.Executions == 0);
  CHECK(Run.retired == 0 && Run.pc == 0x402000);
  ActiveHarness = nullptr;
}

void TestIRQPostedDuringCompile() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.IRQDuringInstall = 1;
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 100, GPR, XMM, X87, 0x402100, 0x202);

  CHECK(WafexDispatchSnapshots(&Run) == WafexInterrupted);
  CHECK(H.Installs == 1 && H.Executions == 0 && H.Releases == 1);
  CHECK(Run.pc == 0x402100 && Run.budget == 100 && Run.retired == 0);
  ActiveHarness = nullptr;
}

void TestPersistentIRQPreemption() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.IRQDuringInstall = 1;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 10, GPR, XMM, X87, 0x402180, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexInterrupted);
  CHECK(H.CompileCalls == 1 && H.PersistentInstallAttempts == 1);
  CHECK(H.Executions == 0 && Run.retired == 0 && Run.budget == 10);
  CHECK(H.ActiveSlots == 1 && H.ReleaseAllCalls == 0);
  std::puts("IRQ preemption: retired=0 budget=10 JIT_entries=0");
  ActiveHarness = nullptr;
}

void TestArchitecturalStateRoundTrip() {
  constexpr uint64_t StartRIP = 0x403000;
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  uint64_t GPR[16];
  uint64_t XMM[16][2];
  uint64_t ST[8][2] {};
  for (uint32_t I = 0; I < 16; ++I) {
    GPR[I] = 0x1020304050607080ULL ^ (uint64_t{I} * 0x0101010101010101ULL);
    XMM[I][0] = 0x8877665544332211ULL + I;
    XMM[I][1] = 0x0123456789abcdefULL ^ I;
  }
  ST[0][0] = 0x8000000000000000ULL;
  ST[0][1] = 0x3fff;
  ST[1][0] = 0;
  ST[1][1] = 0;
  ST[2][0] = 1;
  ST[2][1] = 0;
  ST[3][0] = 0x8000000000000000ULL;
  ST[3][1] = 0x4000;
  ST[4][0] = 0x9000000000000000ULL;
  ST[4][1] = 0x4001;
  ST[5][0] = 0;
  ST[5][1] = 0;
  ST[6][0] = 0xffffffffffffffffULL;
  ST[6][1] = 0x7fff;
  ST[7][0] = 0;
  ST[7][1] = 0;
  const uint16_t Tag = 0xE4E4;
  WafexX87 X87 {
    .st = ST,
    .instruction_pointer = 0x1234567890abcdefULL,
    .control = 0x077f,
    .status = 0xffff,
    .tag = Tag,
  };
  constexpr uint64_t RFlags = 0x0ed7;
  uint64_t ExpectedGPR[16];
  uint64_t ExpectedXMM[16][2];
  uint64_t ExpectedST[8][2];
  std::memcpy(ExpectedGPR, GPR, sizeof(GPR));
  std::memcpy(ExpectedXMM, XMM, sizeof(XMM));
  std::memcpy(ExpectedST, ST, sizeof(ST));
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, StartRIP, RFlags);

  CHECK(WafexDispatchSnapshots(&Run) == WafexSlice);
  CHECK(Run.pc == StartRIP);
  CHECK(Run.flags == RFlags);
  CHECK(Run.fs_base == 0x123456789abcdef0ULL);
  CHECK(Run.gs_base == 0xfedcba9876543210ULL);
  CHECK(Run.mxcsr == 0x1f80);
  CHECK(std::memcmp(GPR, ExpectedGPR, sizeof(GPR)) == 0);
  CHECK(std::memcmp(XMM, ExpectedXMM, sizeof(XMM)) == 0);
  CHECK(Run.x87.control == X87.control);
  CHECK(Run.x87.status == X87.status);
  CHECK(Run.x87.tag == X87.tag);
  CHECK(Run.x87.instruction_pointer == X87.instruction_pointer);
  CHECK(std::memcmp(ST, ExpectedST, sizeof(ST)) == 0);
  ActiveHarness = nullptr;
}

void TestPersistentReuseAcrossSlices() {
  FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};

  WafexRun First = MakeRun(H, 1, GPR, XMM, X87, 0x404000, 0x202);
  CHECK(WafexDispatchPersistent(&First, &Hooks) == WafexSlice);
  CHECK(H.PersistentLookups == 1 && H.PersistentInstalls == 1);
  CHECK(H.PersistentReleases == 0 && First.retired == 1);
  CHECK(H.Stats.cache_hits == 0 && H.Stats.cache_misses == 1);
  CHECK(std::memcmp(H.Trace.data(), "PLCPI", 5) == 0);

  H.EvictionCount = 2;
  WafexRun Second = MakeRun(H, 1, GPR, XMM, X87, 0x404000, 0x202);
  CHECK(WafexDispatchPersistent(&Second, &Hooks) == WafexSlice);
  CHECK(H.PersistentLookups == 2 && H.PersistentInstalls == 1);
  CHECK(Second.hits == 1 && H.PersistentReleases == 0);
  CHECK(H.Stats.cache_hits == 1 && H.Stats.cache_misses == 1);
  CHECK(H.Stats.compiles == 1 && H.Stats.compile_failures == 0);
  CHECK(H.Stats.evictions == 2);
  CHECK(H.Stats.retired_instructions == 2);
  CHECK(H.PreparedCalls == 3);
  CHECK(std::memcmp(H.Trace.data() + 5, "PL", 2) == 0);
  CHECK(H.Stats.invalidation_drains == H.Syncs && H.Stats.invalidation_drains != 0);
  std::puts("Mode0 reuse: compiles=1 hits=1 misses=1 retired=2");
  ActiveHarness = nullptr;
}

void TestPersistentExactBudgetBoundaries() {
  constexpr uint64_t Budgets[] {1, 3, 32, 1000};
  for (const uint64_t Budget : Budgets) {
    FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
    Harness H {};
    ActiveHarness = &H;
    H.Mode = BlockMode::Sequential;
    auto Hooks = MakePersistentHooks(H);
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};
    WafexRun Run = MakeRun(H, Budget, GPR, XMM, X87, 0x404400, 0x202);

    CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexSlice);
    CHECK(Run.budget == 0 && Run.retired == Budget);
    CHECK(Run.pc == 0x404400 + Budget);
    CHECK(H.PersistentInstalls == (Budget + 31) / 32);
    CHECK(H.PersistentReleases == 0);
  }
  ActiveHarness = nullptr;
}

void TestPersistentDefaultWithoutCallbacks() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::Sequential;
  WafexPersistentDispatchHooks Hooks = WAFEX_PERSISTENT_DISPATCH_HOOKS_INIT;
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 3, GPR, XMM, X87, 0x404800, 0x202);

  CHECK(Hooks.enable_direct_chaining == 0);
  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexSlice);
  CHECK(H.Installs == 1 && H.Releases == 1);
  CHECK(Run.retired == 3 && Run.budget == 0);
  ActiveHarness = nullptr;
}

void TestMode1RemainsDisabled() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  auto Hooks = MakePersistentHooks(H, true);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x404900, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexUnsupported);
  CHECK(H.PreparedCalls == 0 && H.PersistentLookups == 0);
  CHECK(H.CompileCalls == 0 && H.PersistentInstallAttempts == 0);
  CHECK(H.ReleaseAllCalls == 1 && H.ActiveSlots == 0);
  std::puts("Mode1: explicit enable rejected; release_all=1");
  ActiveHarness = nullptr;
}

void TestPersistentCrossPageInstructionRetry() {
  FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.NeedSecondPage = 1;
  H.SecondPageBase = 0x409000;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  H.IRQAfterBlock = 1;
  WafexRun Run = MakeRun(H, 8, GPR, XMM, X87, 0x408fff, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexInterrupted);
  CHECK(H.PersistentInstallAttempts == 1 && H.PersistentInstalls == 1);
  CHECK(H.PersistentLookups == 1 && Run.retired == 1 && Run.budget == 7);
  CHECK(H.CompileCalls == 2 && H.Stats.need_pages == 1);
  CHECK(H.CompileLimits[0] == 8 && H.CompileLimits[1] == 1);
  CHECK(H.Stats.compiles == 1 && H.LastInstalledWasmLength == 8);
  CHECK(H.PreparedPageCounts[1] == 2 && H.PreparedGuestBytes[1] == 15);
  CHECK(std::memcmp(H.Trace.data(), "PLCCPI", 6) == 0);

  const uint32_t OldGeneration = H.CodeGeneration;
  H.CodeSecond[0] ^= 0x80;
  H.PendingInvalidation = 1;
  H.IRQ = 0;
  H.IRQAfterBlock = H.Executions + 1;
  WafexRun Changed = MakeRun(H, 8, GPR, XMM, X87, 0x408fff, 0x202);
  CHECK(WafexDispatchPersistent(&Changed, &Hooks) == WafexInterrupted);
  CHECK(H.CodeGeneration == OldGeneration + 1);
  CHECK(H.PersistentLookups == 2 && H.PersistentInstallAttempts == 2);
  CHECK(Changed.retired == 1 && Changed.budget == 7);
  CHECK(H.Stats.cache_misses == 2 && H.Stats.compiles == 2);
  CHECK(H.CompileLimits[2] == 8 && H.CompileLimits[3] == 1);
  CHECK(H.PreparedPageCounts[3] == 2 && H.PreparedGuestBytes[3] == 15);
  CHECK(std::memcmp(H.Trace.data() + 6, "PLCCPI", 6) == 0);
  CHECK(H.ActiveSlots == 1);
  std::puts("Cross-page: NeedPage=1 deps=2 second-page-generation-bump=MISS/recompile");
  ActiveHarness = nullptr;
}

void TestCrossPageNeedPageReturnsFaultBeforeInstall() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.NeedSecondPage = 1;
  H.SecondPageBase = 0x40a000;
  H.SecondPageMissing = 1;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  constexpr uint64_t StartPC = 0x409fff;
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, StartPC, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexFetchFault);
  CHECK(Run.fault_address == StartPC + 1 && Run.fault_access == WafexExecute);
  CHECK(Run.fault_present == 0 && Run.retired == 0 && Run.budget == 1);
  CHECK(H.CompileCalls == 1 && H.Stats.need_pages == 1);
  CHECK(H.PersistentInstallAttempts == 0 && H.PersistentInstalls == 0);
  CHECK(H.ActiveSlots == 0);
  CHECK(H.Stats.cache_misses == 1 && H.Stats.compiles == 0);
  std::puts("Cross-page NeedPage: missing second page returned to Linux; installs=0");
  ActiveHarness = nullptr;
}

void TestCompileFailurePublishesNoSlot() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.CompileFailuresConfigured = 1;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x408000, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexUnsupported);
  CHECK(std::memcmp(H.Trace.data(), "PLC", 3) == 0);
  CHECK(H.CompileCalls == 1 && H.Stats.compile_failures == 1);
  CHECK(H.PersistentInstallAttempts == 0 && H.PersistentInstalls == 0);
  CHECK(H.ActiveSlots == 0 && H.ReleaseAllCalls == 1);
  for (const auto& Entry : H.Entries) CHECK(!Entry.Valid);
  std::puts("Compile failure: install_calls=0 active_slots=0 release_all=1");
  ActiveHarness = nullptr;
}

void TestWritableAndOrderBFlushBypassPersistence() {
  FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.CodeWritable = 1;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x405000, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexSlice);
  CHECK(H.PersistentLookups == 0 && H.PersistentInstalls == 0);
  CHECK(H.TransientInstalls == 1 && H.PersistentReleases == 1);

  H.CodeWritable = 0;
  H.SyncFlagsNext = WafexPersistentNeedDataCacheFlush;
  WafexRun OrderB = MakeRun(H, 1, GPR, XMM, X87, 0x405100, 0x202);
  CHECK(WafexDispatchPersistent(&OrderB, &Hooks) == WafexSlice);
  CHECK(H.Flushes == 1);
  CHECK(H.FlushesAtExecution == 1);
  CHECK(H.TransientInstalls == 2 && H.PersistentInstalls == 0);
  CHECK(H.PersistentReleases == 2);
  CHECK(H.Stats.transient_steps == 2);
  CHECK(H.Stats.compiles == 2 && H.Stats.retired_instructions == 2);
  CHECK(H.Stats.order_b_flushes == 1);
  CHECK(H.Stats.cache_hits == 0 && H.Stats.cache_misses == 0);
  std::puts("Writable/Order-B: transient_steps=2 flushes_before_JIT=1");
  ActiveHarness = nullptr;
}

void TestOrderBDuringCompileUsesTransientRetry() {
  FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.OrderBOnInstall = 1;
  auto Hooks = MakePersistentHooks(H);
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x405200, 0x202);

  CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexSlice);
  CHECK(H.Executions == 1 && Run.retired == 1 && Run.budget == 0);
  CHECK(H.PersistentInstalls == 1 && H.TransientInstalls == 1);
  CHECK(H.Flushes == 1 && H.FlushesAtExecution == 1);
  CHECK(H.PersistentReleases == 1 && H.ActiveSlots == 0);
  CHECK(H.Stats.transient_steps == 1 && H.Stats.order_b_flushes == 1);
}

void TestPersistentExplicitShutdownReleaseAll() {
  Harness H {};
  H.ActiveSlots = 1;
  H.Entries[0] = {.PC = 0x407200, .Handle = 77, .Slot = 71,
                  .Count = 1, .Valid = true};
  auto Hooks = MakePersistentHooks(H);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ReleaseAllCalls == 1 && H.ActiveSlots == 0 && !H.Entries[0].Valid);
}

void TestMTrackGuardedPersistentReuse() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  auto Hooks = MakePersistentHooks(H);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x40b000, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(Run.retired == 1 && Run.budget == 0);
  CHECK(H.MTrackBegins == 1 && H.MTrackAfterFetch == 1);
  CHECK(H.MTrackAfterCompile == 1 && H.MTrackBeforeEntry == 1);
  CHECK(H.CompileCalls == 1 && H.CompileLimits[0] == 1);
  CHECK(H.PersistentInstallAttempts == 1 && H.PersistentInstalls == 1);
  CHECK(H.TransientInstalls == 0 && H.ActiveSlots == 1);

  Run.budget = 1;
  Run.retired = 0;
  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.CompileCalls == 1 && H.PersistentInstallAttempts == 1);
  CHECK(H.PersistentLookups == 2 && H.ActiveSlots == 1);
  CHECK(H.MTrackBeforeEntry == 2);

  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0);
  std::puts("MTRACK_GUARDED_PERSISTENT_REUSE=PASS compiles=1 installs=1 second_lookup=hit active=0");
  ActiveHarness = nullptr;
}

void TestWatchedPCCountsCommonEntryAndActualInvocation() {
  constexpr uint64_t WatchedPC = 0x40bc00;
  constexpr uint64_t N = 4;

  // With MTrack off, the warmed writable page bypasses lookup and installs a
  // transient single-shot block for each dispatch entry.
  {
    Harness H {};
    ActiveHarness = &H;
    H.Mode = BlockMode::RoundTrip;
    H.CodeWritable = 1u;
    auto Hooks = MakePersistentHooks(H);
    WafexExternalMMWatchedPCCountsV1 Counts {.guest_pc = WatchedPC};
    auto WatchHooks = MakeWatchedPCHooks(Counts);
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};

    for (uint64_t I = 0; I < N; ++I) {
      WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, WatchedPC, 0x202);
      CHECK(WafexDispatchPersistentWithSnapshotHooks(
                &Run, &Hooks, &WatchHooks) == WafexSlice);
    }
    CHECK(Counts.common_entry_dispatches == N);
    CHECK(Counts.actual_block_invocations == N);
    CHECK(H.CompileCalls == N && H.PersistentInstallAttempts == N);
    CHECK(H.TransientInstalls == N && H.PersistentInstalls == 0);
    CHECK(H.ActiveSlots == 0);
  }

  // With MTrack guarding enabled, the same PC compiles and installs once;
  // later entries are persistent hits but still count actual invocations.
  {
    Harness H {};
    ActiveHarness = &H;
    H.Mode = BlockMode::RoundTrip;
    auto Hooks = MakePersistentHooks(H);
    WafexExternalMMWatchedPCCountsV1 Counts {.guest_pc = WatchedPC};
    auto WatchHooks = MakeMTrackHooks();
    WatchHooks.hooks_size = WAFEX_SNAPSHOT_DISPATCH_WATCHED_PC_COUNTERS_SIZE;
    WatchHooks.watched_pc_counts = &Counts;
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};

    for (uint64_t I = 0; I < N; ++I) {
      WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, WatchedPC, 0x202);
      CHECK(WafexDispatchPersistentWithSnapshotHooks(
                &Run, &Hooks, &WatchHooks) == WafexSlice);
    }
    CHECK(Counts.common_entry_dispatches == N);
    CHECK(Counts.actual_block_invocations == N);
    CHECK(H.CompileCalls == 1 && H.PersistentInstallAttempts == 1);
    CHECK(H.PersistentInstalls == 1 && H.PersistentLookups == N);
    CHECK(H.ActiveSlots == 1);
    CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
    CHECK(H.ActiveSlots == 0);
  }

  // A zero watch PC is the default-off fast-skip, even when the sidecar exists.
  {
    Harness H {};
    ActiveHarness = &H;
    H.Mode = BlockMode::RoundTrip;
    H.CodeWritable = 1u;
    auto Hooks = MakePersistentHooks(H);
    WafexExternalMMWatchedPCCountsV1 Counts {};
    auto WatchHooks = MakeWatchedPCHooks(Counts);
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};
    WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, WatchedPC, 0x202);
    CHECK(WafexDispatchPersistentWithSnapshotHooks(
              &Run, &Hooks, &WatchHooks) == WafexSlice);
    CHECK(Counts.common_entry_dispatches == 0);
    CHECK(Counts.actual_block_invocations == 0);
    CHECK(H.CompileCalls == 1 && H.TransientInstalls == 1);
  }

  std::puts("MTRACK_WATCHED_PC_COUNTS=PASS off_common=4 off_actual=4 off_compiles=4 guarded_common=4 guarded_actual=4 guarded_compiles=1 watch_zero=fast_skip");
  ActiveHarness = nullptr;
}

void TestMTrackStage2GuardedMultiblockReuse() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::Sequential;
  H.MTrackStage2 = 1u;
  const uint32_t Stage2Mode =
      2u | WAFEX_PERSISTENT_MTRACK_STAGE2;
  auto Hooks = MakePersistentHooks(H, Stage2Mode);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 2, GPR, XMM, X87, 0x40b800, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.MTrackPrefetchBytes == 30u);
  CHECK(H.CompileCalls == 1u && H.CompileLimits[0] == 2u);
  CHECK(H.PersistentInstalls == 1u && H.TransientInstalls == 0u);
  CHECK(H.ActiveSlots == 1u);

  Run.pc = 0x40b800;
  Run.budget = 2u;
  Run.retired = 0u;
  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.CompileCalls == 1u && H.PersistentInstalls == 1u);
  CHECK(H.PersistentLookups == 2u && H.MTrackPrefetchBytes == 30u);
  CHECK(H.ActiveSlots == 1u);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0u);
  std::puts("MTRACK_STAGE2_MULTIBLOCK_REUSE=PASS limit=2 compile=1 install=1 second_lookup=hit active=0");
  ActiveHarness = nullptr;
}

void TestMTrackStage2DirectLinkInvalidation() {
  FEXCore::CPU::GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::Sequential;
  H.DirectLoop = 1u;
  H.DirectNextPC = 0x40b880;
  H.MTrackStage2 = 1u;
  H.MTrackInvalidateAfterExecution = 2u;
  auto Hooks = MakePersistentHooks(
      H, 3u | WAFEX_PERSISTENT_MTRACK_STAGE2, true);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 5, GPR, XMM, X87, 0x40b880, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.CompileCalls == 2u && H.PersistentInstalls == 2u);
  CHECK(H.CodeGeneration == 2u && H.Syncs >= 2u);
  CHECK(H.DirectCacheHits >= 1u && H.StaleSlotJumps == 0u);
  CHECK(H.ActiveSlots == 1u);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1u);
  CHECK(H.ActiveSlots == 0u);
  std::puts("MTRACK_STAGE2_DIRECT_INVALIDATION=PASS guarded=1 warm_edge=1 sync_unlink=1 stale_slot_jumps=0 recompiled=1 active=0");
  ActiveHarness = nullptr;
}

void TestMTrackStage2MixedSpanFallsBackTransient() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.MTrackStage2 = 1u;
  H.MTrackMixedSpan = 1u;
  auto Hooks = MakePersistentHooks(
      H, 2u | WAFEX_PERSISTENT_MTRACK_STAGE2);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 2, GPR, XMM, X87, 0x40b900, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.MTrackFirstPrefetchBytes == 30u);
  CHECK(H.CompileCalls == 2u && H.CompileLimits[0] == 1u &&
        H.CompileLimits[1] == 1u);
  CHECK(H.PersistentInstalls == 0u && H.TransientInstalls == 2u);
  CHECK(H.CacheInsertions == 0u && H.ActiveSlots == 0u);
  std::puts("MTRACK_STAGE2_MIXED_SPAN_FALLBACK=PASS max_span=30 limit=1 persistent=0 links=0 active=0");
  ActiveHarness = nullptr;
}

void TestMTrackStage2RequiresExplicitGuardsAndMultiblock() {
  {
    Harness H {};
    ActiveHarness = &H;
    auto Hooks = MakePersistentHooks(H, WAFEX_PERSISTENT_MTRACK_STAGE2);
    auto MTrackHooks = MakeMTrackHooks();
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};
    WafexRun Run = MakeRun(H, 2, GPR, XMM, X87, 0x40ba00, 0x202);
    CHECK(WafexDispatchPersistentWithSnapshotHooks(
              &Run, &Hooks, &MTrackHooks) == WafexUnsupported);
    CHECK(H.MTrackBegins == 0u && H.CompileCalls == 0u &&
          H.PersistentInstallAttempts == 0u && H.ActiveSlots == 0u);
    ActiveHarness = nullptr;
  }
  {
    Harness H {};
    ActiveHarness = &H;
    auto Hooks = MakePersistentHooks(
        H, 2u | WAFEX_PERSISTENT_MTRACK_STAGE2);
    uint64_t GPR[16] {};
    uint64_t XMM[16][2] {};
    uint64_t ST[8][2] {};
    WafexX87 X87 {.st = ST};
    WafexRun Run = MakeRun(H, 2, GPR, XMM, X87, 0x40bb00, 0x202);
    CHECK(WafexDispatchPersistent(&Run, &Hooks) == WafexUnsupported);
    CHECK(H.MTrackBegins == 0u && H.CompileCalls == 0u &&
          H.PersistentInstallAttempts == 0u && H.ActiveSlots == 0u);
    ActiveHarness = nullptr;
  }
  std::puts("MTRACK_STAGE2_FAIL_CLOSED=PASS missing_multiblock=reject missing_guard_hooks=reject active=0");
}

void TestMTrackRetriesStaleCompileBeforeInstall() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.MTrackRetryAfterCompile = 1;
  auto Hooks = MakePersistentHooks(H);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x40b100, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  if (H.MTrackBegins != 2u || H.MTrackAfterFetch != 2u) {
    std::fprintf(stderr,
                 "MTrack retry counters: begin=%u after_fetch=%u after_compile=%u before_entry=%u compiles=%u installs=%u\n",
                 H.MTrackBegins, H.MTrackAfterFetch, H.MTrackAfterCompile,
                 H.MTrackBeforeEntry, H.CompileCalls,
                 H.PersistentInstallAttempts);
  }
  CHECK(H.MTrackBegins == 2 && H.MTrackAfterFetch == 2);
  CHECK(H.MTrackAfterCompile == 2 && H.MTrackBeforeEntry == 1);
  CHECK(H.CompileCalls == 2 && H.CompileLimits[0] == 1 &&
        H.CompileLimits[1] == 1);
  CHECK(H.PersistentInstallAttempts == 1 && H.PersistentInstalls == 1);
  CHECK(H.ActiveSlots == 1 && Run.retired == 1);

  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0);
  ActiveHarness = nullptr;
}

void TestMTrackRetriesPrepareFailure() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.MTrackPrepareFailures = 1;
  auto Hooks = MakePersistentHooks(H);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x40b200, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.MTrackBegins == 2 && H.MTrackAfterFetch == 2);
  // prepare_block fails before the first compile. The bounded retry must
  // refetch and then compile/install exactly once. The adapter prepares once
  // before lookup and again after compilation, so both successful prepares
  // are counted even though the initial prepare attempt failed.
  CHECK(H.MTrackAfterCompile == 1 && H.MTrackBeforeEntry == 1);
  CHECK(H.CompileCalls == 1 && H.PreparedCalls == 2);
  CHECK(H.PrepareAttempts == 3);
  CHECK(H.PrepareAttemptDecodedCounts[0] == 0 &&
        H.PrepareAttemptDecodedCounts[1] == 0 &&
        H.PrepareAttemptDecodedCounts[2] == 1);
  CHECK(H.PersistentInstallAttempts == 1 && H.PersistentInstalls == 1);
  CHECK(H.ActiveSlots == 1 && Run.retired == 1);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0);
  std::puts("MTRACK_PRE_COMPILE_PREPARE_RETRY=PASS decoded=0 compiles=1 installs=1 active=0");
  ActiveHarness = nullptr;
}

void TestMTrackRetriesPostCompilePrepareFailure() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.MTrackPostCompilePrepareFailures = 1;
  auto Hooks = MakePersistentHooks(H);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x40b280, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.MTrackBegins == 2 && H.MTrackAfterFetch == 2);
  CHECK(H.MTrackAfterCompile == 2 && H.MTrackBeforeEntry == 1);
  CHECK(H.PrepareAttempts == 4 && H.PreparedCalls == 3);
  CHECK(H.PrepareAttemptDecodedCounts[0] == 0 &&
        H.PrepareAttemptDecodedCounts[1] == 1 &&
        H.PrepareAttemptDecodedCounts[2] == 0 &&
        H.PrepareAttemptDecodedCounts[3] == 1);
  CHECK(H.CompileCalls == 2 && H.CompileLimits[0] == 1 &&
        H.CompileLimits[1] == 1);
  CHECK(H.PersistentInstallAttempts == 1 && H.PersistentInstalls == 1);
  CHECK(H.ActiveSlots == 1 && Run.retired == 1);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0);
  std::puts("MTRACK_POST_COMPILE_PREPARE_RETRY=PASS decoded=1 compiles=2 installs=1 released=1 active=0");
  ActiveHarness = nullptr;
}

void TestMTrackRetriesInstallFailure() {
  Harness H {};
  ActiveHarness = &H;
  H.Mode = BlockMode::RoundTrip;
  H.MTrackInstallFailures = 1;
  auto Hooks = MakePersistentHooks(H);
  auto MTrackHooks = MakeMTrackHooks();
  uint64_t GPR[16] {};
  uint64_t XMM[16][2] {};
  uint64_t ST[8][2] {};
  WafexX87 X87 {.st = ST};
  WafexRun Run = MakeRun(H, 1, GPR, XMM, X87, 0x40b300, 0x202);

  CHECK(WafexDispatchPersistentWithSnapshotHooks(
            &Run, &Hooks, &MTrackHooks) == WafexSlice);
  CHECK(H.MTrackBegins == 2 && H.MTrackAfterFetch == 2);
  CHECK(H.MTrackAfterCompile == 2 && H.MTrackBeforeEntry == 1);
  // Each attempt prepares once before lookup and once after compilation.
  CHECK(H.CompileCalls == 2 && H.PreparedCalls == 4);
  CHECK(H.PrepareAttempts == 4);
  CHECK(H.PrepareAttemptDecodedCounts[0] == 0 &&
        H.PrepareAttemptDecodedCounts[1] == 1 &&
        H.PrepareAttemptDecodedCounts[2] == 0 &&
        H.PrepareAttemptDecodedCounts[3] == 1);
  CHECK(H.PersistentInstallAttempts == 2 && H.PersistentInstalls == 1);
  CHECK(H.ActiveSlots == 1 && Run.retired == 1);
  CHECK(WafexPersistentDispatchReleaseAll(&Hooks) == 1);
  CHECK(H.ActiveSlots == 0);
  std::puts("MTRACK_INSTALL_RETRY=PASS attempts=2 installs=1 released=1 active=0");
  ActiveHarness = nullptr;
}
} // namespace

int main() {
  TestExactBudgetBoundaries();
  TestTightLoopIRQPreemption();
  TestPendingIRQWinsEmptySlice();
  TestIRQPostedDuringCompile();
  TestPersistentIRQPreemption();
  TestArchitecturalStateRoundTrip();
  TestPersistentDefaultWithoutCallbacks();
  TestMode1RemainsDisabled();
  TestPersistentCrossPageInstructionRetry();
  TestCrossPageNeedPageReturnsFaultBeforeInstall();
  TestCompileFailurePublishesNoSlot();
  TestPersistentExactBudgetBoundaries();
  TestPersistentReuseAcrossSlices();
  TestWritableAndOrderBFlushBypassPersistence();
  TestOrderBDuringCompileUsesTransientRetry();
  TestPersistentExplicitShutdownReleaseAll();
  TestMTrackGuardedPersistentReuse();
  TestWatchedPCCountsCommonEntryAndActualInvocation();
  TestMTrackStage2GuardedMultiblockReuse();
  TestMTrackStage2DirectLinkInvalidation();
  TestMTrackStage2MixedSpanFallsBackTransient();
  TestMTrackStage2RequiresExplicitGuardsAndMultiblock();
  TestMTrackRetriesStaleCompileBeforeInstall();
  TestMTrackRetriesPrepareFailure();
  TestMTrackRetriesPostCompilePrepareFailure();
  TestMTrackRetriesInstallFailure();
  std::puts("TestSnapshotDispatch: budget, IRQ, and opt-in MTrack reuse passed; direct chaining disabled");
  return 0;
}
