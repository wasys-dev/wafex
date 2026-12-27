// SPDX-License-Identifier: MIT
#include "Interface/Utils/GeneratedCodeTransport.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <vector>

namespace {
uint32_t g_next_arena = 1;
uint32_t g_next_slot = 1;

void Require(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "TestGeneratedCodeEviction FAIL: %s\n", Msg);
    std::abort();
  }
}
} // namespace

extern "C" {
uint32_t fex_jit_create() {
  return g_next_arena++;
}

uint32_t fex_jit_destroy(uint32_t) {
  return 1;
}

uint64_t fex_jit_publish(uint32_t, uint32_t, uint8_t const*, size_t, uint32_t Count) {
  const uint32_t First = g_next_slot;
  g_next_slot += Count;
  return First;
}

uint32_t fex_jit_release(uint32_t, uint32_t) {
  return 1;
}

uint64_t fex_jit_invoke(uint32_t, uint32_t, uint32_t, uint64_t Frame) {
  return Frame;
}
}

int main() {
  // 8 slots max, 800 bytes max: watermark is 7 slots / 700 bytes, target is 6 slots / 600 bytes.
  // Fill all 8 slots with 100 bytes each (total 800 bytes).
  // Mark slots 1..6 hot (UseScore > 0), leave slot 7 cold (UseScore == 0) with 100 bytes,
  // and slot 8 hot (UseScore > 0) with 100 bytes.
  // Target requires freeing at least 2 slots and 200 bytes.
  // Pass 0 selects cold slot 7 (RemainingSlots: 7, RemainingBytes: 700) and decays slots 1..6, 8.
  // BUG on old code: Pass 1 re-selects slot 7 (duplicate!) and subtracts Count/Bytes again;
  // with a slightly larger cold generation (e.g. 2 slots in a 10-slot pool), Pass 1 underflows
  // RemainingSlots/RemainingBytes to ~0ULL and wipes every slot in the entire cache!
  {
    g_next_arena = 1;
    g_next_slot = 1;
    FEXCore::CPU::GeneratedCodeTransport Transport({
      .MaximumMemoryPages = 16,
      .MaximumSlots = 8,
      .MaximumModuleBytes = 800,
    });
    auto Cfg = Transport.MakeCodeManagerConfig(1);
    const uint8_t Bytes[100] {};
    uint64_t Slots[8] {};
    for (uint32_t I = 0; I < 8; ++I) {
      Require(Cfg.Commit(Cfg.UserData, I + 1, Bytes, sizeof(Bytes), &Slots[I], 1), "Commit failed");
    }
    // Make slots 1..6 and 8 hot; leave slot 7 cold.
    for (uint32_t I = 0; I < 8; ++I) {
      if (I == 6) continue;
      for (int K = 0; K < 16; ++K) {
        Transport.MarkUsed(Slots[I]);
      }
    }

    auto Victims = Transport.SelectEvictionSlots();
    std::unordered_set<uint64_t> Unique(Victims.begin(), Victims.end());
    if (Unique.size() != Victims.size()) {
      std::fprintf(stderr, "DUPLICATE_VICTIMS total=%zu unique=%zu\n", Victims.size(), Unique.size());
      std::abort();
    }
    Require(Victims.size() >= 2 && Victims.size() < 8, "Expected partial eviction meeting target without wiping all slots");
    Require(std::find(Victims.begin(), Victims.end(), Slots[6]) != Victims.end(), "Cold slot 7 must be evicted");
  }

  // Underflow repro: 10 slots, 1000 bytes; target is 7 slots / 750 bytes.
  // Gen 1 (slots 1..2, 200 bytes) is cold; gens 2..5 (2 slots each, 200 bytes) are hot.
  // Pass 0 selects gen 1 (Remaining: 8 slots / 800 bytes > target 7 / 750).
  // Pass 1 re-selects gen 1 -> old code emits duplicates and over-decrements Remaining.
  {
    g_next_arena = 1;
    g_next_slot = 1;
    FEXCore::CPU::GeneratedCodeTransport Transport({
      .MaximumMemoryPages = 16,
      .MaximumSlots = 10,
      .MaximumModuleBytes = 1000,
    });
    auto Cfg = Transport.MakeCodeManagerConfig(2);
    const uint8_t Bytes[200] {};
    uint64_t GenSlots[5][2] {};
    for (uint32_t G = 0; G < 5; ++G) {
      Require(Cfg.Commit(Cfg.UserData, G + 1, Bytes, sizeof(Bytes), GenSlots[G], 2), "Batch commit failed");
    }
    // Keep gens 1..4 hot (especially gen 4 very hot, gen 1..3 warm).
    for (uint32_t G = 1; G < 5; ++G) {
      const int Reps = (G == 4) ? 16 : 2;
      for (int K = 0; K < Reps; ++K) {
        Transport.MarkUsed(GenSlots[G][0]);
      }
    }

    auto Victims = Transport.SelectEvictionSlots();
    std::unordered_set<uint64_t> Unique(Victims.begin(), Victims.end());
    if (Unique.size() != Victims.size()) {
      std::fprintf(stderr, "BATCH_DUPLICATE_VICTIMS total=%zu unique=%zu\n", Victims.size(), Unique.size());
      std::abort();
    }
    // Freeing cold gen 0 (2 slots, 200 bytes) + 1 warm gen (2 slots, 200 bytes) = 4 slots reaches target (6 <= 7, 600 <= 750).
    // Hottest gen 4 (slots 9, 10) must be preserved!
    Require(Victims.size() == 4, "Expected exactly 2 generations (4 slots) evicted");
    Require(std::find(Victims.begin(), Victims.end(), GenSlots[4][0]) == Victims.end(), "Hottest gen must survive");
    Require(std::find(Victims.begin(), Victims.end(), GenSlots[4][1]) == Victims.end(), "Hottest gen must survive");
  }

  // Case 3: Single large cold generation (700 bytes, 1 slot) + 3 hot small generations (100 bytes, 1 slot each).
  // Total = 4 slots / 1000 bytes (Target = 3 slots / 750 bytes).
  // Without marking selected + saturating subtraction, Pass 1 subtracts 700 from 300 -> size_t underflow!
  {
    g_next_arena = 1;
    g_next_slot = 1;
    FEXCore::CPU::GeneratedCodeTransport Transport({
      .MaximumMemoryPages = 16,
      .MaximumSlots = 8,
      .MaximumModuleBytes = 1000,
    });
    auto Cfg = Transport.MakeCodeManagerConfig(1);
    const uint8_t Big[700] {};
    const uint8_t Small[100] {};
    uint64_t S[4] {};
    Require(Cfg.Commit(Cfg.UserData, 1, Big, sizeof(Big), &S[0], 1), "Big commit failed");
    for (uint32_t I = 1; I < 4; ++I) {
      Require(Cfg.Commit(Cfg.UserData, I + 1, Small, sizeof(Small), &S[I], 1), "Small commit failed");
      for (int K = 0; K < 16; ++K) {
        Transport.MarkUsed(S[I]);
      }
    }
    auto Victims = Transport.SelectEvictionSlots();
    std::unordered_set<uint64_t> Unique(Victims.begin(), Victims.end());
    Require(Unique.size() == Victims.size(), "No duplicates in big-cold eviction");
    Require(Victims.size() == 1 && Victims[0] == S[0], "Evicting big cold gen alone satisfies target");
  }

  // Case 4: Exact size_t byte-underflow repro.
  // 8 slots, 1000 bytes max -> TargetSlots = 6, TargetBytes = 750.
  // Slot 1 is cold (550 bytes); slots 2..8 are hot (60 bytes each, total 970 bytes).
  // Pass 0 selects slot 1: RemainingSlots = 7 (> 6), RemainingBytes = 420 (<= 750).
  // Without AlreadySelected, Pass 1 re-selects slot 1 and underflows RemainingBytes
  // (420 - 550 -> ~0ULL), preventing early exit and wiping all 8 slots.
  {
    g_next_arena = 1;
    g_next_slot = 1;
    FEXCore::CPU::GeneratedCodeTransport Transport({
      .MaximumMemoryPages = 16,
      .MaximumSlots = 8,
      .MaximumModuleBytes = 1000,
    });
    auto Cfg = Transport.MakeCodeManagerConfig(1);
    const uint8_t Big[550] {};
    const uint8_t Small[60] {};
    uint64_t S[8] {};
    Require(Cfg.Commit(Cfg.UserData, 1, Big, sizeof(Big), &S[0], 1), "Case 4 big commit failed");
    for (uint32_t I = 1; I < 8; ++I) {
      Require(Cfg.Commit(Cfg.UserData, I + 1, Small, sizeof(Small), &S[I], 1), "Case 4 small commit failed");
      const int Reps = (I == 7) ? 16 : 2;
      for (int K = 0; K < Reps; ++K) {
        Transport.MarkUsed(S[I]);
      }
    }
    auto Victims = Transport.SelectEvictionSlots();
    std::unordered_set<uint64_t> Unique(Victims.begin(), Victims.end());
    Require(Unique.size() == Victims.size(), "No duplicates in byte-underflow case");
    Require(Victims.size() == 2, "Exactly 2 slots must be evicted (no underflow wipe)");
    Require(std::find(Victims.begin(), Victims.end(), S[0]) != Victims.end(), "Cold big slot must be evicted");
    Require(std::find(Victims.begin(), Victims.end(), S[7]) == Victims.end(), "Hottest slot must survive");
  }

  std::printf("TestGeneratedCodeEviction: all checks passed\n");
  return 0;
}
