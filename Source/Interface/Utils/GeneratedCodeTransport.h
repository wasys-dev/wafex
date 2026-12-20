// SPDX-License-Identifier: MIT
#pragma once

// This optional bridge has no native import stubs or default dispatcher role.
#if defined(__wasm64__)
#include "Interface/Core/CodeManager.h"
#include "Interface/Core/GuestPreIRCache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace FEXCore::CPU {

/** Single-context owner of a private host generated-code arena. The transport
 * binds to the executing Worker on first publication. It must outlive its
 * CodeManager and all calls made through Invoke, including at destruction. */
class GeneratedCodeTransport final {
public:
  struct Config {
    uint64_t MaximumMemoryPages = 0;
    uint32_t MaximumSlots = 0;
    size_t MaximumModuleBytes = 192 * 1024 * 1024;
  };

  explicit GeneratedCodeTransport(Config Config_);
  ~GeneratedCodeTransport();
  GeneratedCodeTransport(GeneratedCodeTransport const&) = delete;
  GeneratedCodeTransport& operator=(GeneratedCodeTransport const&) = delete;
  GeneratedCodeTransport(GeneratedCodeTransport&&) = delete;
  GeneratedCodeTransport& operator=(GeneratedCodeTransport&&) = delete;

  BatchModuleCodeManager::Config MakeCodeManagerConfig(uint32_t BlocksPerGeneration = 128);
  uint64_t Invoke(uint64_t Slot, uint64_t Frame);
  void MarkUsed(uint64_t Slot);
  // Select complete generations at a quiescent point. The caller invalidates
  // the corresponding lookups and handles before returning slots to the host.
  [[nodiscard]] std::vector<uint64_t> SelectEvictionSlots();
  /** Child-only repair after private-memory cloning into a fresh Worker.
   * Begin detaches the borrowed parent arena without a host operation. Clear
   * CodeManager handles and lookup caches before Finish creates a new arena.
   * Failure requires the child to exit rather than resume generated code.
   */
  bool BeginForkChildReset();
  bool FinishForkChildReset();
  bool ShouldEvictBeforeCompilation() const;
  uint64_t PeekGuestPreIR(GuestPreIRRecord& Record);
  bool BindGuestPreIR(uint32_t Generation, uint64_t CandidateToken, uint64_t ExpectedCodeHashLo, uint64_t& OutSlot);
  bool RecordGuestPreIR(uint32_t Generation, const GuestPreIRRecord& Record);
  uint32_t LastGeneration() const noexcept { return LastSuccessfulGeneration; }
  bool HasGeneration() const noexcept { return HasSuccessfulGeneration; }

private:
  struct SlotRecord {
    uint32_t Generation = 0;
    uint32_t Ordinal = 0;
    uint32_t Count = 0;
    bool Occupied = false;
    size_t Bytes = 0; // Stored once, on the first slot of each generation.
    uint8_t UseScore = 0; // Saturating frequency/recency score, stored on the first slot.
  };
  static bool CommitAdapter(void*, uint32_t, uint8_t const*, size_t, uint64_t*, size_t);
  static CodeReleaseResult ReleaseAdapter(void*, uint32_t, uint64_t const*, size_t);
  bool IsOwnedByCurrentThread() const;
  bool ClaimOwnerForCommit();
  bool CreateOwnedArena();
  bool Commit(uint32_t, uint8_t const*, size_t, uint64_t*, size_t);
  CodeReleaseResult Release(uint32_t, uint64_t const*, size_t);

  Config Cfg;
  std::vector<SlotRecord> Slots;
  std::atomic<uint64_t> OwnerToken {0};
  uint32_t ID = 0;
  uint32_t ActiveInvocations = 0;
  uint32_t OccupiedSlots = 0;
  size_t LiveModuleBytes = 0;
  size_t EvictionCursor = 1;
  uint32_t LastSuccessfulGeneration = 0;
  bool HasSuccessfulGeneration = false;
  bool ForkChildResetting = false;
  bool Poisoned = false;
};

} // namespace FEXCore::CPU
#endif
