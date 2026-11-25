// SPDX-License-Identifier: MIT
#include "Interface/Utils/GeneratedCodeTransport.h"

#if defined(__wasm64__)
#include <exception>
#include <limits>
#include <stdexcept>

extern "C" {
__attribute__((import_module("fex_jit_v1"), import_name("create")))
uint32_t fex_jit_create();
__attribute__((import_module("fex_jit_v1"), import_name("destroy")))
uint32_t fex_jit_destroy(uint32_t);
__attribute__((import_module("fex_jit_v1"), import_name("publish")))
uint64_t fex_jit_publish(uint32_t, uint32_t, uint8_t const*, size_t, uint32_t);
__attribute__((import_module("fex_jit_v1"), import_name("release")))
uint32_t fex_jit_release(uint32_t, uint32_t);
__attribute__((import_module("fex_jit_v1"), import_name("invoke")))
uint64_t fex_jit_invoke(uint32_t, uint32_t, uint32_t, uint64_t);
}

namespace FEXCore::CPU {

GeneratedCodeTransport::GeneratedCodeTransport(Config Config_) : Cfg{Config_} {
  static_assert(sizeof(size_t) == 8, "generated code transport requires wasm64");
  if (Cfg.MaximumMemoryPages == 0 || Cfg.MaximumSlots == 0 || Cfg.MaximumModuleBytes < 2) {
    throw std::invalid_argument("generated code transport requires memory, slot, and byte limits");
  }
  // All bookkeeping allocation precedes arena creation and publication.
  Slots.resize(static_cast<size_t>(Cfg.MaximumSlots) + 1);
  ID = fex_jit_create();
  if (ID == 0) {
    throw std::runtime_error("generated code arena creation failed");
  }
}

GeneratedCodeTransport::~GeneratedCodeTransport() {
  // Destroying the owner during an invocation would also invalidate the stack
  // guard and CodeManager user-data pointer. It is a lifecycle violation.
  if (ActiveInvocations != 0) {
    std::terminate();
  }
  if (ID != 0 && fex_jit_destroy(ID) != 1) {
    std::terminate();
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
  if (ID == 0 || ActiveInvocations != 0 || Poisoned || ForkChildResetting) {
    return false;
  }
  // The copied number belongs to the parent Worker. Never release or destroy
  // it through the child's host registry, even if that registry reuses IDs.
  ID = 0;
  ForkChildResetting = true;
  return true;
}

bool GeneratedCodeTransport::FinishForkChildReset() {
  if (!ForkChildResetting || ID != 0 || ActiveInvocations != 0 || Poisoned ||
      OccupiedSlots != 0 || LiveModuleBytes != 0) {
    return false;
  }
  try {
    const uint32_t FreshID = fex_jit_create();
    if (FreshID == 0) {
      return false;
    }
    ID = FreshID;
    ForkChildResetting = false;
    EvictionCursor = 1;
    // Keep the copied generation high-water mark: the child's CodeManager
    // also retains its monotonically increasing generation numbering.
    return true;
  } catch (...) {
    return false;
  }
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
  if (Poisoned || ForkChildResetting || ID == 0 || !Bytes || Size == 0 || !TableSlots || Count == 0 || Count > Cfg.MaximumSlots) {
    return false;
  }
  // CodeManager never wraps its generation counter. Failed publications leave
  // this marker unchanged, so that exact generation remains retryable.
  if ((HasSuccessfulGeneration && Generation <= LastSuccessfulGeneration) ||
      Count > Cfg.MaximumSlots - OccupiedSlots ||
      Size > Cfg.MaximumModuleBytes - LiveModuleBytes) {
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
  if ((!ForkChildResetting && ID == 0) || !TableSlots || Count == 0 || Count > Cfg.MaximumSlots) {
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
  if (Slot == 0 || Slot > Cfg.MaximumSlots || !Slots[Slot].Occupied) {
    return;
  }
  Slots[Slot - Slots[Slot].Ordinal].Referenced = true;
}

std::vector<uint64_t> GeneratedCodeTransport::SelectEvictionSlots() {
  if (Poisoned || ID == 0 || !ShouldEvictBeforeCompilation()) {
    return {};
  }

  const size_t TargetSlots = static_cast<uint64_t>(Cfg.MaximumSlots) * 3 / 8;
  const size_t TargetBytes = Cfg.MaximumModuleBytes / 8 * 3 + Cfg.MaximumModuleBytes % 8 * 3 / 8;
  size_t RemainingSlots = OccupiedSlots;
  size_t RemainingBytes = LiveModuleBytes;
  std::vector<uint64_t> Selected;
  Selected.reserve(OccupiedSlots);
  const auto Scan = [&] {
    for (size_t Scanned = 0; Scanned < Cfg.MaximumSlots; ++Scanned) {
      const size_t First = EvictionCursor;
      if (++EvictionCursor == Slots.size()) {
        EvictionCursor = 1;
      }
      auto& Record = Slots[First];
      if (!Record.Occupied || Record.Ordinal != 0) {
        continue;
      }
      if (Record.Referenced) {
        Record.Referenced = false;
        continue;
      }
      for (size_t Offset = 0; Offset < Record.Count; ++Offset) {
        Selected.push_back(First + Offset);
      }
      RemainingSlots -= Record.Count;
      RemainingBytes -= Record.Bytes;
      if (RemainingSlots <= TargetSlots && RemainingBytes <= TargetBytes) {
        break;
      }
    }
  };
  Scan();
  // A wholly referenced arena still needs room for the next compilation.
  // That sweep has aged each generation, with no prior selections to repeat.
  if (Selected.empty()) {
    Scan();
  }
  return Selected;
}

uint64_t GeneratedCodeTransport::Invoke(uint64_t Slot, uint64_t Frame) {
  if (Poisoned || ID == 0 || Slot == 0 || Slot > Cfg.MaximumSlots || !Slots[Slot].Occupied) {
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
