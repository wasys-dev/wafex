// SPDX-License-Identifier: MIT
#include "Interface/Utils/GeneratedCodeTransport.h"

#if defined(__wasm64__)
#include <exception>
#include <limits>
#include <stdexcept>

#ifndef WAFEX_CODE_ARENA_IMPORT_MODULE
#define WAFEX_CODE_ARENA_IMPORT_MODULE "wasm_code_arena"
#endif

extern "C" {
__attribute__((import_module(WAFEX_CODE_ARENA_IMPORT_MODULE), import_name("create")))
uint32_t fex_jit_create();
__attribute__((import_module(WAFEX_CODE_ARENA_IMPORT_MODULE), import_name("destroy")))
uint32_t fex_jit_destroy(uint32_t);
__attribute__((import_module(WAFEX_CODE_ARENA_IMPORT_MODULE), import_name("publish")))
uint64_t fex_jit_publish(uint32_t, uint32_t, uint8_t const*, size_t, uint32_t);
__attribute__((import_module(WAFEX_CODE_ARENA_IMPORT_MODULE), import_name("release")))
uint32_t fex_jit_release(uint32_t, uint32_t);
__attribute__((import_module(WAFEX_CODE_ARENA_IMPORT_MODULE), import_name("invoke")))
uint64_t fex_jit_invoke(uint32_t, uint32_t, uint32_t, uint64_t);
}

namespace FEXCore::CPU {
namespace {

constinit std::atomic<uint64_t> NextThreadToken {1};
constinit thread_local uint64_t ThreadToken = 0;

uint64_t AllocateThreadToken() {
  auto Token = NextThreadToken.load(std::memory_order_relaxed);
  while (Token != std::numeric_limits<uint64_t>::max()) {
    if (NextThreadToken.compare_exchange_weak(Token, Token + 1, std::memory_order_relaxed)) {
      return Token;
    }
  }
  return 0;
}

} // namespace

GeneratedCodeTransport::GeneratedCodeTransport(Config Config_) : Cfg{Config_} {
  static_assert(sizeof(size_t) == 8, "generated code transport requires wasm64");
  if (Cfg.MaximumMemoryPages == 0 || Cfg.MaximumSlots == 0 || Cfg.MaximumModuleBytes < 2) {
    throw std::invalid_argument("generated code transport requires memory, slot, and byte limits");
  }
}

GeneratedCodeTransport::~GeneratedCodeTransport() {
  if (!IsOwnedByCurrentThread()) {
    // A joined thread can be reaped by a different Worker. Only the owning
    // Worker's lifetime can clean up its remaining host arena in that case.
    return;
  }
  // Destroying the owner during an invocation would also invalidate the stack
  // guard and CodeManager user-data pointer. It is a lifecycle violation.
  if (ActiveInvocations != 0) {
    std::terminate();
  }
  if (ID != 0 && fex_jit_destroy(ID) != 1) {
    std::terminate();
  }
}

bool GeneratedCodeTransport::IsOwnedByCurrentThread() const {
  return ThreadToken != 0 && OwnerToken.load(std::memory_order_acquire) == ThreadToken;
}

bool GeneratedCodeTransport::ClaimOwnerForCommit() {
  auto Owner = OwnerToken.load(std::memory_order_acquire);
  if (Owner != 0) {
    return Owner == ThreadToken;
  }
  if (ThreadToken == 0) {
    ThreadToken = AllocateThreadToken();
  }
  return ThreadToken != 0 &&
         OwnerToken.compare_exchange_strong(Owner, ThreadToken, std::memory_order_acq_rel);
}

bool GeneratedCodeTransport::CreateOwnedArena() {
  try {
    if (Slots.empty()) {
      Slots.resize(static_cast<size_t>(Cfg.MaximumSlots) + 1);
    }
    ID = fex_jit_create();
    return ID != 0;
  } catch (...) {
    return false;
  }
}

BatchModuleCodeManager::Config GeneratedCodeTransport::MakeCodeManagerConfig(uint32_t BlocksPerGeneration) {
  BatchModuleCodeManager::Config Result;
  Result.BlocksPerGeneration = BlocksPerGeneration;
  Result.MaximumMemoryPages = Cfg.MaximumMemoryPages;
  Result.MaximumTableSlot = Cfg.MaximumSlots;
  Result.UserData = this;
  Result.Commit = CommitAdapter;
  Result.Release = ReleaseAdapter;
  return Result;
}

bool GeneratedCodeTransport::BeginForkChildReset() {
  if (ActiveInvocations != 0 || Poisoned || ForkChildResetting) {
    return false;
  }
  const uint64_t ChildToken = AllocateThreadToken();
  if (ChildToken == 0) {
    return false;
  }
  // The copied number belongs to the parent Worker. Never release or destroy
  // it through the child's host registry, even if that registry reuses IDs.
  // The private snapshot copied the parent's TLS too.
  ThreadToken = ChildToken;
  OwnerToken.store(ChildToken, std::memory_order_release);
  ID = 0;
  ForkChildResetting = true;
  return true;
}

bool GeneratedCodeTransport::FinishForkChildReset() {
  if (!IsOwnedByCurrentThread() || !ForkChildResetting || ID != 0 || ActiveInvocations != 0 || Poisoned ||
      OccupiedSlots != 0 || LiveModuleBytes != 0) {
    return false;
  }
  if (!CreateOwnedArena()) {
    return false;
  }
  ForkChildResetting = false;
  EvictionCursor = 1;
  // Keep the copied generation high-water mark: the child's CodeManager
  // also retains its monotonically increasing generation numbering.
  return true;
}

bool GeneratedCodeTransport::CommitAdapter(void* UserData, uint32_t Generation, uint8_t const* Bytes,
                                         size_t Size, uint64_t* TableSlots, size_t Count) {
  return UserData && static_cast<GeneratedCodeTransport*>(UserData)->Commit(Generation, Bytes, Size, TableSlots, Count);
}

CodeReleaseResult GeneratedCodeTransport::ReleaseAdapter(void* UserData, uint32_t Generation,
                                                        uint64_t const* TableSlots, size_t Count) {
  return UserData ? static_cast<GeneratedCodeTransport*>(UserData)->Release(Generation, TableSlots, Count)
                  : CodeReleaseResult::Unsupported;
}

bool GeneratedCodeTransport::Commit(uint32_t Generation, uint8_t const* Bytes, size_t Size,
                                  uint64_t* TableSlots, size_t Count) {
  if (!Bytes || Size == 0 || Size > Cfg.MaximumModuleBytes || !TableSlots || Count == 0 ||
      Count > Cfg.MaximumSlots || !ClaimOwnerForCommit() || Poisoned || ForkChildResetting) {
    return false;
  }
  // CodeManager never wraps its generation counter. Failed publications leave
  // this marker unchanged, so that exact generation remains retryable.
  if ((HasSuccessfulGeneration && Generation <= LastSuccessfulGeneration) ||
      Count > Cfg.MaximumSlots - OccupiedSlots ||
      Size > Cfg.MaximumModuleBytes - LiveModuleBytes) {
    return false;
  }
  if (ID == 0 && !CreateOwnedArena()) {
    OwnerToken.store(0, std::memory_order_release);
    return false;
  }
  const uint64_t First = fex_jit_publish(ID, Generation, Bytes, Size, static_cast<uint32_t>(Count));
  if (First == 0) {
    return false;
  }
  bool Valid = First <= Cfg.MaximumSlots && Count <= static_cast<uint64_t>(Cfg.MaximumSlots) - First + 1;
  bool Overlapped = false;
  if (Valid) {
    for (size_t I = 0; I < Count; ++I) {
      if (Slots[First + I].Occupied) {
        Valid = false;
        Overlapped = true;
      }
    }
  }
  if (!Valid) {
    Poisoned = true;
    // A false Commit must not leave a published generation behind. If undo
    // cannot confirm reclamation, resuming/retrying is not safe.
    if (fex_jit_release(ID, Generation) != 1 || Overlapped) {
      std::terminate();
    }
    return false;
  }
  for (size_t I = 0; I < Count; ++I) {
    Slots[First + I] = {Generation, static_cast<uint32_t>(I), static_cast<uint32_t>(Count), true,
                        I == 0 ? Size : 0};
    TableSlots[I] = First + I;
  }
  OccupiedSlots += static_cast<uint32_t>(Count);
  LiveModuleBytes += Size;
  LastSuccessfulGeneration = Generation;
  HasSuccessfulGeneration = true;
  return true;
}

CodeReleaseResult GeneratedCodeTransport::Release(uint32_t Generation, uint64_t const* TableSlots, size_t Count) {
  if (!IsOwnedByCurrentThread()) {
    return CodeReleaseResult::Deferred;
  }
  if ((!ForkChildResetting && ID == 0) || Slots.empty() || !TableSlots || Count == 0 || Count > Cfg.MaximumSlots) {
    return CodeReleaseResult::Unsupported;
  }
  const uint64_t First = TableSlots[0];
  if (First == 0 || First > Cfg.MaximumSlots || Count > static_cast<uint64_t>(Cfg.MaximumSlots) - First + 1) {
    return CodeReleaseResult::Unsupported;
  }
  for (size_t I = 0; I < Count; ++I) {
    const auto& Slot = Slots[First + I];
    if (TableSlots[I] != First + I || !Slot.Occupied || Slot.Generation != Generation || Slot.Ordinal != I || Slot.Count != Count) {
      return CodeReleaseResult::Unsupported;
    }
  }
  if (!ForkChildResetting) {
    const auto Result = fex_jit_release(ID, Generation);
    if (Result == 0) {
      return CodeReleaseResult::Deferred;
    }
    if (Result != 1) {
      return CodeReleaseResult::Unsupported;
    }
  }
  LiveModuleBytes -= Slots[First].Bytes;
  for (size_t I = 0; I < Count; ++I) {
    Slots[First + I] = {};
  }
  OccupiedSlots -= static_cast<uint32_t>(Count);
  return CodeReleaseResult::Released;
}

void GeneratedCodeTransport::MarkUsed(uint64_t Slot) {
  if (!IsOwnedByCurrentThread() || ID == 0 || Slot == 0 || Slot > Cfg.MaximumSlots || !Slots[Slot].Occupied) {
    return;
  }
  auto& Score = Slots[Slot - Slots[Slot].Ordinal].UseScore;
  constexpr uint8_t MaxScore = std::numeric_limits<uint8_t>::max();
  Score = Score <= MaxScore - 16 ? static_cast<uint8_t>(Score + 16) : MaxScore;
}

bool GeneratedCodeTransport::ShouldEvictBeforeCompilation() const {
  // Keep 12.5% headroom for compilation by callbacks nested beneath a generated call.
  const size_t SlotWatermark = (static_cast<uint64_t>(Cfg.MaximumSlots) * 7 + 7) / 8;
  const size_t ByteWatermark = (Cfg.MaximumModuleBytes / 8) * 7 + (Cfg.MaximumModuleBytes % 8) * 7 / 8;
  return IsOwnedByCurrentThread() && ID != 0 && !Poisoned && ActiveInvocations == 0 &&
         (OccupiedSlots >= SlotWatermark || LiveModuleBytes >= ByteWatermark);
}

uint64_t GeneratedCodeTransport::PeekGuestPreIR(GuestPreIRRecord& Record) {
  if (!ClaimOwnerForCommit() || Poisoned || ForkChildResetting) {
    return 0;
  }
  if (ID == 0 && !CreateOwnedArena()) {
    OwnerToken.store(0, std::memory_order_release);
    return 0;
  }
  return fex_jit_publish(
    ID, 0, reinterpret_cast<uint8_t const*>(&Record), sizeof(Record),
    static_cast<uint32_t>(kGuestPreIRPeek));
}

bool GeneratedCodeTransport::BindGuestPreIR(uint32_t Generation, uint64_t CandidateToken,
                                            uint64_t ExpectedCodeHashLo, uint64_t& OutSlot) {
  OutSlot = 0;
  if (CandidateToken == 0 || !ClaimOwnerForCommit() || Poisoned || ForkChildResetting) {
    return false;
  }
  if ((HasSuccessfulGeneration && Generation <= LastSuccessfulGeneration) ||
      OccupiedSlots >= Cfg.MaximumSlots) {
    return false;
  }
  if (ID == 0 && !CreateOwnedArena()) {
    OwnerToken.store(0, std::memory_order_release);
    return false;
  }
  GuestPreIRBindRequest Req {CandidateToken, ExpectedCodeHashLo};
  const uint64_t Slot = fex_jit_publish(
    ID, Generation, reinterpret_cast<uint8_t const*>(&Req), sizeof(Req),
    static_cast<uint32_t>(kGuestPreIRBind));
  if (Slot == 0) {
    return false;
  }
  if (Slot > Cfg.MaximumSlots || Slots[Slot].Occupied) {
    Poisoned = true;
    if (fex_jit_release(ID, Generation) != 1 || (Slot <= Cfg.MaximumSlots && Slots[Slot].Occupied)) {
      std::terminate();
    }
    return false;
  }
  Slots[Slot] = {Generation, 0, 1, true, 0};
  OccupiedSlots += 1;
  LastSuccessfulGeneration = Generation;
  HasSuccessfulGeneration = true;
  OutSlot = Slot;
  return true;
}

bool GeneratedCodeTransport::RecordGuestPreIR(uint32_t Generation, const GuestPreIRRecord& Record) {
  if (!IsOwnedByCurrentThread() || ID == 0 || Poisoned || ForkChildResetting ||
      !ValidateGuestPreIRSpan(Record.GuestRIP, Record.SpanLen)) {
    return false;
  }
  return fex_jit_publish(
    ID, Generation, reinterpret_cast<uint8_t const*>(&Record), sizeof(Record),
    static_cast<uint32_t>(kGuestPreIRRecord)) != 0;
}

std::vector<uint64_t> GeneratedCodeTransport::SelectEvictionSlots() {
  if (!ShouldEvictBeforeCompilation()) {
    return {};
  }

  const size_t TargetSlots = static_cast<uint64_t>(Cfg.MaximumSlots) * 3 / 4;
  const size_t TargetBytes = (Cfg.MaximumModuleBytes / 4) * 3 + (Cfg.MaximumModuleBytes % 4) * 3 / 4;
  size_t RemainingSlots = OccupiedSlots;
  size_t RemainingBytes = LiveModuleBytes;
  std::vector<uint64_t> Selected;
  Selected.reserve(OccupiedSlots);
  std::vector<uint8_t> AlreadySelected(Slots.size(), 0);
  const auto Scan = [&] {
    for (size_t Scanned = 0; Scanned < Cfg.MaximumSlots; ++Scanned) {
      const size_t First = EvictionCursor;
      if (++EvictionCursor == Slots.size()) {
        EvictionCursor = 1;
      }
      auto& Record = Slots[First];
      if (!Record.Occupied || Record.Ordinal != 0 || AlreadySelected[First]) {
        continue;
      }
      if (Record.UseScore > 0) {
        Record.UseScore >>= 1;
        continue;
      }
      AlreadySelected[First] = 1;
      for (size_t Offset = 0; Offset < Record.Count; ++Offset) {
        Selected.push_back(First + Offset);
      }
      RemainingSlots = Record.Count <= RemainingSlots ? RemainingSlots - Record.Count : 0;
      RemainingBytes = Record.Bytes <= RemainingBytes ? RemainingBytes - Record.Bytes : 0;
      if (RemainingSlots <= TargetSlots && RemainingBytes <= TargetBytes) {
        return true;
      }
    }
    return false;
  };
  // Up to 8 decay passes (255 >> 8 == 0) plus 1 final pass to evict zeroed slots.
  for (int Pass = 0; Pass < 9; ++Pass) {
    if (Scan()) {
      break;
    }
  }
  return Selected;
}

uint64_t GeneratedCodeTransport::Invoke(uint64_t Slot, uint64_t Frame) {
  if (!IsOwnedByCurrentThread() || Poisoned || ID == 0 || Slot == 0 ||
      Slot > Cfg.MaximumSlots || !Slots[Slot].Occupied) {
    throw std::invalid_argument("unknown generated code transport slot");
  }
  if (ActiveInvocations == std::numeric_limits<uint32_t>::max()) {
    throw std::overflow_error("generated code invocation depth exhausted");
  }
  struct InvocationGuard {
    uint32_t& Count;
    explicit InvocationGuard(uint32_t& Count_) : Count{Count_} { ++Count; }
    ~InvocationGuard() { --Count; }
  } Guard{ActiveInvocations};
  MarkUsed(Slot);
  const auto Record = Slots[Slot];
  return fex_jit_invoke(ID, Record.Generation, Record.Ordinal, Frame);
}

} // namespace FEXCore::CPU
#endif
