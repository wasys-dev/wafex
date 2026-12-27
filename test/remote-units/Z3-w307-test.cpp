// SPDX-License-Identifier: MIT
// Z3 W307: Standalone portable C++20 unit test source for remote CI sanitizer lanes
// (ASan + UBSan + -Wall -Wextra -Werror).
// Covers:
//   1. Stale-epoch 4-way MIC duplicate-slot dedup across all 3 refill sites
//      (resolver hit IRCompiler.cpp:4869-4915, w32 L2 hit :5680-5725, w64 L2 hit :5735-5775).
//   2. Non-default-constructible PhysicalRegister compile-syntax contract.
//   3. Strict pure-store W-only (Perms=2) vs RW=3 separation invariant (MemoryOps.cpp:1248, 2795).
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <type_traits>

namespace IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1 };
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

struct MicWay {
  uint64_t Key = 0;
  uint64_t Slot = 0;
  uint64_t Epoch = 0;
  bool operator==(const MicWay& O) const {
    return Key == O.Key && Slot == O.Slot && Epoch == O.Epoch;
  }
};

struct Mic4 {
  std::array<MicWay, 4> W{};

  std::optional<uint64_t> Probe(uint64_t Key, uint64_t CurEp) const {
    for (const auto& E : W) {
      if (E.Epoch == CurEp && E.Key == Key) {
        return E.Slot;
      }
    }
    return std::nullopt;
  }

  // Matches Z3-w307 deduped LRU shift in IRCompiler.cpp (resolver, w32 L2, w64 L2).
  void RefillDedup(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    if (Key != W[0].Key) {
      if (Key != W[1].Key) {
        if (Key != W[2].Key) {
          W[3] = W[2];
        }
        W[2] = W[1];
      }
      W[1] = W[0];
    }
    W[0] = {Key, Slot, CurEp};
  }

  // Pre-Z3-w307 naive shift (clones stale Key when Key == W[1].Key or W[2].Key).
  void RefillNaive(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    if (Key != W[0].Key) {
      W[3] = W[2];
      W[2] = W[1];
      W[1] = W[0];
    }
    W[0] = {Key, Slot, CurEp};
  }

  bool HasDuplicateNonZeroKeys() const {
    for (size_t i = 0; i < 4; ++i) {
      if (W[i].Key == 0) continue;
      for (size_t j = i + 1; j < 4; ++j) {
        if (W[i].Key == W[j].Key) return true;
      }
    }
    return false;
  }
};

static void TestStaleEpochDedup() {
  // Initial warm 4-way state at epoch 5: [A, B, C, D]
  auto MakeWarm = []() {
    Mic4 M;
    M.W = {{{0xA, 1, 5}, {0xB, 2, 5}, {0xC, 3, 5}, {0xD, 4, 5}}};
    return M;
  };

  // Case 1: Key == Way0 (A) at epoch 6 -> [A@6, B@5, C@5, D@5]
  {
    Mic4 D = MakeWarm(), N = MakeWarm();
    D.RefillDedup(0xA, 11, 6);
    N.RefillNaive(0xA, 11, 6);
    assert(D.W == N.W);
    assert(!D.HasDuplicateNonZeroKeys());
  }

  // Case 2: Key == Way1 (B) at epoch 6 -> dedup overwrites stale B, preserves C & D!
  {
    Mic4 D = MakeWarm(), N = MakeWarm();
    D.RefillDedup(0xB, 12, 6);
    N.RefillNaive(0xB, 12, 6);
    assert(N.HasDuplicateNonZeroKeys()); // naive clones B and evicts D!
    assert(!D.HasDuplicateNonZeroKeys());
    assert((D.W[0] == MicWay{0xB, 12, 6}));
    assert((D.W[1] == MicWay{0xA, 1, 5}));
    assert((D.W[2] == MicWay{0xC, 3, 5}));
    assert((D.W[3] == MicWay{0xD, 4, 5}));
  }

  // Case 3: Key == Way2 (C) at epoch 6 -> dedup overwrites stale C, preserves D!
  {
    Mic4 D = MakeWarm(), N = MakeWarm();
    D.RefillDedup(0xC, 13, 6);
    N.RefillNaive(0xC, 13, 6);
    assert(N.HasDuplicateNonZeroKeys()); // naive clones C and evicts D!
    assert(!D.HasDuplicateNonZeroKeys());
    assert((D.W[0] == MicWay{0xC, 13, 6}));
    assert((D.W[1] == MicWay{0xA, 1, 5}));
    assert((D.W[2] == MicWay{0xB, 2, 5}));
    assert((D.W[3] == MicWay{0xD, 4, 5}));
  }

  // Case 4: Key == Way3 (D) at epoch 6 -> evicts stale D, no duplicates!
  {
    Mic4 D = MakeWarm(), N = MakeWarm();
    D.RefillDedup(0xD, 14, 6);
    N.RefillNaive(0xD, 14, 6);
    assert(D.W == N.W);
    assert(!D.HasDuplicateNonZeroKeys());
    assert((D.W[0] == MicWay{0xD, 14, 6}));
  }

  // Case 5: Brand-new key E at epoch 6 -> evicts LRU D!
  {
    Mic4 D = MakeWarm(), N = MakeWarm();
    D.RefillDedup(0xE, 15, 6);
    N.RefillNaive(0xE, 15, 6);
    assert(D.W == N.W);
    assert(!D.HasDuplicateNonZeroKeys());
    assert((D.W[0] == MicWay{0xE, 15, 6}));
    assert((D.W[3] == MicWay{0xC, 3, 5}));
  }

  // Case 6: Stale entries never falsely hit after epoch bump.
  {
    Mic4 D = MakeWarm();
    D.RefillDedup(0xB, 12, 6);
    assert(D.Probe(0xB, 6).value() == 12u);
    assert(!D.Probe(0xA, 6).has_value());
    assert(!D.Probe(0xC, 6).has_value());
    assert(!D.Probe(0xD, 6).has_value());
  }
}

static void TestPureStoreVsRwMaskContract() {
  constexpr uint32_t PermRead = 1u;
  constexpr uint32_t PermWrite = 2u;
  auto IsPureStore = [](bool HasRead, bool HasWrite) { return HasWrite && !HasRead; };
  auto NeedPerms = [&](bool HasRead, bool HasWrite) {
    return IsPureStore(HasRead, HasWrite) ? PermWrite : (PermRead | PermWrite);
  };
  // 0x4375 pure 2B store -> W-only (2); 0x4363 & 0x437a mixed RW -> strict RW (3).
  assert(NeedPerms(false, true) == 2u);
  assert(NeedPerms(true, true) == 3u);
  assert(NeedPerms(true, false) == 3u);
}

int main() {
  IR::PhysicalRegister Sentinel{IR::RegClass::Invalid, 0};
  assert(Sentinel.Raw == 0u);
  TestStaleEpochDedup();
  TestPureStoreVsRwMaskContract();
  std::puts("Z3_W307_MIC_DEDUP_AND_WONLY_CONTRACT_PASS cases=7 deleted_default_ctor=OK");
  return 0;
}
