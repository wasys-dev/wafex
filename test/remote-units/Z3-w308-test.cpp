// SPDX-License-Identifier: MIT
// Z3 W308: Standalone portable C++20 unit test source for remote CI sanitizer lanes
// (ASan + UBSan + -Wall -Wextra -Werror).
// Covers:
//   1. Indirect CALL exit (BranchHint::Call) upgraded 1-way (g=3) -> 2-way LRU MIC (g=6):
//      alternating 2-target call sequence upgrades 0% -> 100% warm hit rate.
//   2. Negative scope checks: indirect JMP (BranchHint::None) remains strictly 1-way (g=3),
//      and RET (BranchHint::Return) remains strictly 4-way (g=12).
//   3. Graceful fallback to 1-way when PrivateGlobalMICTracker hits MaxGlobals = 32u.
//   4. w32/w64 L2-hit LRU parity (Z3-w304), stale-epoch dedup (Z3-w307), and
//      PhysicalRegister deleted-default-ctor static_assert.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <type_traits>

namespace IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1 };
enum class BranchHint : uint8_t { None = 0, Call, Return, CheckTF };
union PhysicalRegister {
  uint8_t Raw;
  struct {
    uint8_t Reg : 5;
    uint8_t Class : 3;
  };
  PhysicalRegister(RegClass C, uint8_t R) : Reg(R), Class(uint8_t(C)) {}
  static const PhysicalRegister Invalid() { return PhysicalRegister(RegClass::Invalid, 0); }
};
static_assert(!std::is_default_constructible_v<PhysicalRegister>);
static_assert(sizeof(PhysicalRegister) == 1);
} // namespace IR

struct MicTracker {
  static constexpr uint32_t MaxGlobals = 32u;
  uint32_t Allocated = 0u;
  std::optional<uint32_t> Allocate(uint32_t Count) {
    if (Count == 0 || Allocated + Count > MaxGlobals) {
      return std::nullopt;
    }
    const uint32_t Start = Allocated;
    Allocated += Count;
    return Start;
  }
};

// Mirrors IRCompiler.cpp:5247-5257 & :5545-5555 after Z3-w308.
static uint32_t PlanMicWays(IR::BranchHint Hint, MicTracker& Tracker, bool ActiveSingleRetMod) {
  const bool IsReturnExit = (Hint == IR::BranchHint::Return);
  const bool IsIndirectCallExit = (Hint == IR::BranchHint::Call);
  const auto Way0 = Tracker.Allocate(3u);
  if (!Way0.has_value()) return 0u;
  const auto Way1 = (IsReturnExit || IsIndirectCallExit) ? Tracker.Allocate(3u) : std::nullopt;
  if (!Way1.has_value()) return 1u;
  if (ActiveSingleRetMod && IsReturnExit && Tracker.Allocated + 6u <= MicTracker::MaxGlobals) {
    (void)Tracker.Allocate(3u);
    (void)Tracker.Allocate(3u);
    return 4u;
  }
  return 2u;
}

struct MicWay {
  uint64_t Key = 0;
  uint64_t Slot = 0;
  uint64_t Epoch = 0;
  bool operator==(const MicWay& O) const {
    return Key == O.Key && Slot == O.Slot && Epoch == O.Epoch;
  }
};

struct MicSim {
  uint32_t Ways = 1;
  std::array<MicWay, 4> W{};
  uint32_t Hits = 0;
  uint32_t Misses = 0;

  std::optional<uint64_t> Probe(uint64_t Key, uint64_t Ep) {
    for (uint32_t i = 0; i < Ways; ++i) {
      if (W[i].Epoch == Ep && W[i].Key == Key) {
        ++Hits;
        return W[i].Slot;
      }
    }
    ++Misses;
    return std::nullopt;
  }

  void Refill(uint64_t Key, uint64_t Slot, uint64_t Ep) {
    if (Ways >= 2 && Key != W[0].Key) {
      if (Ways >= 4 && Key != W[1].Key) {
        if (Key != W[2].Key) {
          W[3] = W[2];
        }
        W[2] = W[1];
      }
      W[1] = W[0];
    }
    W[0] = {Key, Slot, Ep};
  }
};

static void TestScopeMatrixAndCapFallback() {
  // Indirect CALL -> strictly 2 ways (6 globals)
  {
    MicTracker T;
    assert(PlanMicWays(IR::BranchHint::Call, T, true) == 2u);
    assert(T.Allocated == 6u);
  }
  // Indirect JMP (BranchHint::None) -> strictly 1 way (3 globals, unchanged!)
  {
    MicTracker T;
    assert(PlanMicWays(IR::BranchHint::None, T, true) == 1u);
    assert(T.Allocated == 3u);
  }
  // RET -> strictly 4 ways (12 globals, unchanged!)
  {
    MicTracker T;
    assert(PlanMicWays(IR::BranchHint::Return, T, true) == 4u);
    assert(T.Allocated == 12u);
  }
  // Graceful cap fallback: 27/32 already allocated -> indirect CALL gets 1 way (30/32)
  {
    MicTracker T;
    T.Allocated = 27u;
    assert(PlanMicWays(IR::BranchHint::Call, T, true) == 1u);
    assert(T.Allocated == 30u);
  }
}

static void TestAlternating2TargetIndirectCall() {
  const std::array<uint64_t, 10> Seq = {
    0xA000, 0xB000, // cold misses
    0xA000, 0xB000, 0xA000, 0xB000, 0xA000, 0xB000, 0xA000, 0xB000, // 8 warm calls
  };
  MicSim Old1Way{1}, NewW32{2}, NewW64{2};
  uint64_t Ep = 9;
  for (uint64_t K : Seq) {
    const uint64_t Slot = K >> 4;
    if (!Old1Way.Probe(K, Ep)) Old1Way.Refill(K, Slot, Ep);
    if (!NewW32.Probe(K, Ep)) NewW32.Refill(K, Slot, Ep);
    if (!NewW64.Probe(K, Ep)) NewW64.Refill(K, Slot, Ep);
    assert(NewW32.W == NewW64.W); // w32/w64 LRU parity (Z3-w304)
  }
  assert(Old1Way.Hits == 0u && Old1Way.Misses == 10u);
  assert(NewW32.Hits == 8u && NewW32.Misses == 2u); // 100% warm hit rate!
  assert(NewW32.Hits == NewW64.Hits && NewW32.Misses == NewW64.Misses);

  // Epoch bump invalidates stale way cleanly and never duplicates key in 2-way MIC.
  Ep = 10;
  assert(!NewW32.Probe(0xA000, Ep).has_value());
  NewW32.Refill(0xA000, 0xA10, Ep);
  assert(NewW32.W[0].Key == 0xA000 && NewW32.W[0].Epoch == 10u);
  assert(NewW32.W[1].Key == 0xB000 && NewW32.W[1].Epoch == 9u);
  assert(!NewW32.Probe(0xB000, Ep).has_value());
  NewW32.Refill(0xB000, 0xB10, Ep);
  assert(NewW32.W[0].Key == 0xB000 && NewW32.W[1].Key == 0xA000);
}

int main() {
  IR::PhysicalRegister Sentinel{IR::RegClass::Invalid, 0};
  assert(Sentinel.Raw == 0u);
  TestScopeMatrixAndCapFallback();
  TestAlternating2TargetIndirectCall();
  std::puts("Z3_W308_INDIRECT_CALL_2WAY_MIC_PASS cases=6 deleted_default_ctor=OK");
  return 0;
}
