// SPDX-License-Identifier: MIT
// Host unit test executing BranchFoldHelpers.h (shared with
// BranchFoldingPass.cpp TryFoldAndZero) against an SSA use-count tracker.
#include "Interface/IR/Passes/BranchFoldHelpers.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using FEXCore::CPU::Wasm64::MatchSingleBitIndex;
using FEXCore::CPU::Wasm64::TryFoldAndZeroBitTest;

namespace {

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::abort();
  }
}

enum class MockCond { EQ, NEQ, TSTZ, TSTNZ };

struct MockNode {
  int Uses {0};
  bool IsConst {false};
  uint64_t ConstVal {0};
  bool Removed {false};
};

struct MockFoldResult {
  bool Folded {false};
  MockCond Cond {MockCond::EQ};
  int Cmp1Id {-1};
  int Cmp2Id {-1};
  uint64_t BitIndex {0};
  std::vector<MockNode> Nodes;
};

MockFoldResult RunMockFold(
    bool IsEq, bool Is32Bit,
    bool Src1IsConst, uint64_t Src1Val,
    bool Src2IsConst, uint64_t Src2Val) {
  MockFoldResult R {};
  // 0: Val1/Src1, 1: Val2/Src2, 2: ZeroConst, 3: AndOp, 4: CondJump
  R.Nodes.resize(5);
  R.Nodes[0] = {1, Src1IsConst, Src1Val, false};
  R.Nodes[1] = {1, Src2IsConst, Src2Val, false};
  R.Nodes[2] = {1, true, 0, false};
  R.Nodes[3] = {1, false, 0, false};
  R.Nodes[4] = {0, false, 0, false};

  R.Cond = IsEq ? MockCond::EQ : MockCond::NEQ;
  R.Cmp1Id = 3;
  R.Cmp2Id = 2;

  auto ReplaceArg = [&](int Slot, int NewId) {
    int& Cur = (Slot == 0) ? R.Cmp1Id : R.Cmp2Id;
    if (Cur >= 0) {
      --R.Nodes[Cur].Uses;
      RequireTrue(R.Nodes[Cur].Uses >= 0, "negative use count");
    }
    Cur = NewId;
    ++R.Nodes[NewId].Uses;
  };

  int DeadAnd = -1;
  R.Folded = TryFoldAndZeroBitTest(
      IsEq, Is32Bit,
      Src1IsConst, Src1Val,
      Src2IsConst, Src2Val,
      [&](bool ValueIsSrc2) {
        ReplaceArg(0, ValueIsSrc2 ? 1 : 0);
      },
      [&](uint64_t BitIndex) {
        R.BitIndex = BitIndex;
        R.Nodes.push_back({0, true, BitIndex, false});
        ReplaceArg(1, static_cast<int>(R.Nodes.size() - 1));
      },
      [&](bool UseTstZ) {
        R.Cond = UseTstZ ? MockCond::TSTZ : MockCond::TSTNZ;
      },
      [&]() {
        DeadAnd = 3;
      });

  if (DeadAnd >= 0) {
    RequireTrue(R.Nodes[DeadAnd].Uses == 0, "Dead AndOp still has live uses");
    R.Nodes[DeadAnd].Removed = true;
    --R.Nodes[0].Uses;
    --R.Nodes[1].Uses;
  }
  return R;
}

} // namespace

int main() {
  // 1. 32-bit (x & 0x4) == 0 -> TSTZ(x, 2) with exact SSA use counts.
  {
    const auto R = RunMockFold(true, true, false, 0, true, 0x4ULL);
    RequireTrue(R.Folded, "32-bit mask 0x4 should fold");
    RequireTrue(R.Cond == MockCond::TSTZ, "EQ -> TSTZ");
    RequireTrue(R.Cmp1Id == 0 && R.BitIndex == 2, "mask 0x4 -> bit index 2 (not 4)");
    RequireTrue(R.Nodes[0].Uses == 1 && R.Nodes[1].Uses == 0 && R.Nodes[2].Uses == 0, "SSA counts after fold");
    RequireTrue(R.Nodes[3].Removed && R.Nodes[5].Uses == 1, "AndOp removed, InlineConst live");
  }

  // 2. 32-bit commutative (0x80000000 & x) != 0 -> TSTNZ(x, 31).
  {
    const auto R = RunMockFold(false, true, true, 0x80000000ULL, false, 0);
    RequireTrue(R.Folded, "32-bit commutative mask 0x80000000 should fold");
    RequireTrue(R.Cond == MockCond::TSTNZ, "NEQ -> TSTNZ");
    RequireTrue(R.Cmp1Id == 1 && R.BitIndex == 31, "mask 0x80000000 -> bit index 31");
    RequireTrue(R.Nodes[0].Uses == 0 && R.Nodes[1].Uses == 1 && R.Nodes[3].Removed, "commutative SSA counts");
  }

  // 3. 64-bit (x & 0x100000000) == 0 -> TSTZ(x, 32); 32-bit must reject!
  {
    const auto R64 = RunMockFold(true, false, false, 0, true, 0x100000000ULL);
    RequireTrue(R64.Folded && R64.BitIndex == 32 && R64.Cond == MockCond::TSTZ, "64-bit bit 32 fold");
    const auto R32 = RunMockFold(true, true, false, 0, true, 0x100000000ULL);
    RequireTrue(!R32.Folded && R32.Cond == MockCond::EQ && R32.Cmp1Id == 3 && R32.Cmp2Id == 2, "32-bit upper-only rejected");
    RequireTrue(R32.Nodes[3].Uses == 1 && !R32.Nodes[3].Removed, "unfolded AndOp untouched");
  }

  // 4. 32-bit (x & 0x100000004) == 0 -> masked to 32-bit is 0x4 -> bit 2.
  {
    const auto R = RunMockFold(true, true, false, 0, true, 0x100000004ULL);
    RequireTrue(R.Folded && R.BitIndex == 2, "32-bit masked 0x100000004 -> bit 2");
  }

  // 5. 64-bit sign bit 0x8000000000000000 -> bit 63.
  {
    const auto R = RunMockFold(false, false, false, 0, true, 0x8000000000000000ULL);
    RequireTrue(R.Folded && R.Cond == MockCond::TSTNZ && R.BitIndex == 63, "64-bit bit 63 fold");
  }

  // 6. Reject zero, multi-bit, all-ones, and non-constant masks.
  const uint64_t BadMasks[] = {0ULL, 0x3ULL, 0x5ULL, 0x101ULL, 0xFFFFFFFFULL, ~0ULL};
  for (uint64_t M : BadMasks) {
    RequireTrue(!MatchSingleBitIndex(M, true).has_value(), "32-bit bad mask rejected");
    RequireTrue(!MatchSingleBitIndex(M, false).has_value(), "64-bit bad mask rejected");
    const auto R = RunMockFold(true, false, false, 0, true, M);
    RequireTrue(!R.Folded && R.Nodes[3].Uses == 1 && !R.Nodes[3].Removed, "bad mask leaves IR untouched");
  }
  {
    const auto R = RunMockFold(false, false, false, 0, false, 0);
    RequireTrue(!R.Folded && R.Cond == MockCond::NEQ && R.Cmp1Id == 3 && R.Cmp2Id == 2, "non-const rejected");
  }

  // 7. Semantic check: every valid single-bit fold matches (x & mask) == 0.
  const uint64_t TestVals[] = {0ULL, 1ULL, 4ULL, 0x10ULL, 0x55AAULL, 0x80000000ULL, 0x100000000ULL, ~0ULL};
  for (uint32_t B = 0; B < 64; ++B) {
    const uint64_t Mask = 1ULL << B;
    const auto Idx = MatchSingleBitIndex(Mask, false);
    RequireTrue(Idx.has_value() && *Idx == B, "single-bit index exact");
    for (uint64_t X : TestVals) {
      const bool OrigEq = (X & Mask) == 0;
      const bool TstZ = ((X >> *Idx) & 1ULL) == 0;
      RequireTrue(OrigEq == TstZ, "TSTZ equivalence");
    }
  }

  std::printf("BRANCH_FOLDING_AND_ZERO_TEST_PASS cases=7\n");
  return 0;
}
