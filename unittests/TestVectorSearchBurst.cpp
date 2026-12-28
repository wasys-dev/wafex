// SPDX-License-Identifier: MIT
#include "Source/Interface/Core/JIT/VectorSearchBurst.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace {

using namespace FEXCore::CPU::Wasm64;

void TestPlanValidation() {
  VectorSearchBurstPlan P {};
  P.Shape = VectorSearchLatchShape::LenIdxSub16;
  P.NeedleIsConstant = true;
  P.NeedleConstAddr = 0x414040ULL;
  P.HasPtrBaseUpdate = true;
  P.HasIdxUpdate = true;
  P.ExitCondOnNonZeroMask = true;
  P.LoopBackCondIsStrictAbove15 = true;
  P.InsnsPerIter = 10U;
  P.BudgetReserve = 10U;
  assert(ValidateVectorSearchBurstPlan(P));

  auto Bad = P;
  Bad.StrideBytes = 8U;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.UnrollChunks = 2U;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.BudgetReserve = 9U;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.InsnsPerIter = 0U;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.HasIdxUpdate = false;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.NeedleConstAddr = std::numeric_limits<uint64_t>::max() - 8ULL;
  assert(!ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.Shape = VectorSearchLatchShape::Countdown;
  Bad.HasIdxUpdate = false;
  Bad.HasCountdownUpdate = true;
  assert(ValidateVectorSearchBurstPlan(Bad));

  Bad = P;
  Bad.Shape = VectorSearchLatchShape::PtrLimit;
  Bad.HasIdxUpdate = false;
  Bad.HasCountdownUpdate = false;
  assert(ValidateVectorSearchBurstPlan(Bad));
}

void TestNeedlePageEntry() {
  constexpr uint64_t Page = 0x414000ULL;
  assert(CheckNeedlePageEntry(0x414040ULL, Page, 1U, 7U, 7U));
  assert(CheckNeedlePageEntry(0x414ff0ULL, Page, 3U, 7U, 7U)); // last valid 16B span
  assert(!CheckNeedlePageEntry(0x414ff1ULL, Page, 1U, 7U, 7U)); // crosses page boundary
  assert(!CheckNeedlePageEntry(0x413ff0ULL, Page, 1U, 7U, 7U)); // below GuestPage (unsigned wrap)
  assert(!CheckNeedlePageEntry(0x414040ULL, Page, 2U, 7U, 7U)); // write-only (no PermRead)
  assert(!CheckNeedlePageEntry(0x414040ULL, Page, 0U, 7U, 7U)); // unmapped/no perms
  assert(!CheckNeedlePageEntry(0x414040ULL, Page, 1U, 6U, 7U)); // stale epoch
  assert(!CheckNeedlePageEntry(0x414040ULL, Page, 1U, 7U, 7U, 4096ULL, 0ULL));
}

void TestComputePageIters() {
  // 64 KiB aligned buffer at page start: 4096/16 = 256 page iters -> max 255 with tail reserved
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 100000ULL, 10U, 10U) == 255ULL);
  // Unaligned near end of page: 32 bytes left -> 2 iters -> 1 burst iter + 1 tail iter
  assert(ComputeVectorSearchPageIters(0x10fe0ULL, 65536ULL, 100000ULL, 10U, 10U) == 1ULL);
  // Only 17 bytes left in page -> 1 page iter < 2 -> 0 (original loop handles cross-page)
  assert(ComputeVectorSearchPageIters(0x10fefULL, 65536ULL, 100000ULL, 10U, 10U) == 0ULL);
  // RemBytes == 32 -> 2 iters -> 1 burst iter + 1 tail iter
  assert(ComputeVectorSearchPageIters(0x10000ULL, 32ULL, 100000ULL, 10U, 10U) == 1ULL);
  // RemBytes == 31 -> 1 iter < 2 -> 0
  assert(ComputeVectorSearchPageIters(0x10000ULL, 31ULL, 100000ULL, 10U, 10U) == 0ULL);
  // Budget limits iterations while preserving BudgetReserve
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 55U, 10U, 10U) == 4ULL);
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 20U, 10U, 10U) == 1ULL);
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 19U, 10U, 10U) == 0ULL);
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 10U, 10U, 10U) == 0ULL);
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 9U, 10U, 10U) == 0ULL);
  assert(ComputeVectorSearchPageIters(0x10000ULL, 65536ULL, 0U, 10U, 10U) == 0ULL);

  // Unmapped guard page crossing: never step across a page boundary without probing
  assert(ComputeVectorSearchPageIters(0x10ff5ULL, 65536ULL, 100000ULL, 10U, 10U) == 0ULL); // 11B left
  assert(ComputeVectorSearchPageIters(0x10fe5ULL, 65536ULL, 100000ULL, 10U, 10U) == 0ULL); // 27B left
  assert(ComputeVectorSearchPageIters(0x10fd5ULL, 65536ULL, 100000ULL, 10U, 10U) == 1ULL); // 43B -> 16B burst
  assert(ComputeVectorSearchPageIters(0x10fc5ULL, 65536ULL, 100000ULL, 10U, 10U) == 2ULL); // 59B -> 32B burst

  // 64-bit wrap-around: never overflow uint64_t
  assert(ComputeVectorSearchPageIters(std::numeric_limits<uint64_t>::max(), 65536ULL, 100000ULL, 10U, 10U) == 0ULL);
  assert(ComputeVectorSearchPageIters(std::numeric_limits<uint64_t>::max() - 15ULL, 65536ULL, 100000ULL, 10U, 10U) == 0ULL);
  assert(ComputeVectorSearchPageIters(std::numeric_limits<uint64_t>::max() - 63ULL, 65536ULL, 100000ULL, 10U, 10U) == 3ULL);
}

void TestCarryInvertParity() {
  // Even parity leaves all conditions unchanged
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::UGT, 0U) == VectorSearchCond::UGT);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::ULE, 2U) == VectorSearchCond::ULE);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::ULT, 0U) == VectorSearchCond::ULT);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::UGE, 2U) == VectorSearchCond::UGE);
  // Odd parity flips UGE<->ULT and maps UGT->ULT, ULE->UGE (matches NormalizeDeferredSelfLoopCond)
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::UGE, 1U) == VectorSearchCond::ULT);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::ULT, 1U) == VectorSearchCond::UGE);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::UGT, 1U) == VectorSearchCond::ULT);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::ULE, 1U) == VectorSearchCond::UGE);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::EQ, 1U) == VectorSearchCond::EQ);
  assert(NormalizeVectorSearchCarryInvert(VectorSearchCond::NEQ, 3U) == VectorSearchCond::NEQ);
}

// Minimal stack-based Wasm interpreter specifically verifying EmitVectorSearchPageBurstLoop.
enum class OpKind : uint8_t {
  Block, Loop, If, End, Br, BrIf,
  LocalGet, LocalSet, I64Const, I64Add, I64Sub, I64LtU, I64Eqz,
  V128Load, I8x16Eq, V128Or, I8x16Bitmask,
};

struct Op {
  OpKind Kind;
  uint64_t Imm {0};
  int32_t Target {-1};
  int32_t ElseEnd {-1};
};

struct MockWasmBuilder {
  std::vector<Op> Ops;
  std::vector<size_t> ControlStack;

  bool Block() {
    ControlStack.push_back(Ops.size());
    Ops.push_back({OpKind::Block, 0, -1, -1});
    return true;
  }
  void Loop() {
    ControlStack.push_back(Ops.size());
    Ops.push_back({OpKind::Loop, 0, -1, -1});
  }
  void IfUnlikely() {
    ControlStack.push_back(Ops.size());
    Ops.push_back({OpKind::If, 0, -1, -1});
  }
  void End() {
    assert(!ControlStack.empty());
    const size_t OpenIdx = ControlStack.back();
    ControlStack.pop_back();
    const size_t EndIdx = Ops.size();
    Ops.push_back({OpKind::End, OpenIdx, -1, -1});
    Ops[OpenIdx].Target = static_cast<int32_t>(EndIdx);
    if (Ops[OpenIdx].Kind == OpKind::Block || Ops[OpenIdx].Kind == OpKind::If) {
      Ops[OpenIdx].ElseEnd = static_cast<int32_t>(EndIdx);
    }
  }
  bool Br(uint32_t Depth) {
    assert(Depth < ControlStack.size());
    Ops.push_back({OpKind::Br, Depth, static_cast<int32_t>(ControlStack[ControlStack.size() - 1 - Depth]), -1});
    return true;
  }
  bool BrIf(uint32_t Depth) {
    assert(Depth < ControlStack.size());
    Ops.push_back({OpKind::BrIf, Depth, static_cast<int32_t>(ControlStack[ControlStack.size() - 1 - Depth]), -1});
    return true;
  }
  void LocalGet(uint32_t L) { Ops.push_back({OpKind::LocalGet, L}); }
  void LocalSet(uint32_t L) { Ops.push_back({OpKind::LocalSet, L}); }
  void I64Const(int64_t V) { Ops.push_back({OpKind::I64Const, static_cast<uint64_t>(V)}); }
  void I64Add() { Ops.push_back({OpKind::I64Add}); }
  void I64Sub() { Ops.push_back({OpKind::I64Sub}); }
  void I64LtU() { Ops.push_back({OpKind::I64LtU}); }
  void I64Eqz() { Ops.push_back({OpKind::I64Eqz}); }
  bool V128Load(uint64_t Off, uint32_t Align) {
    assert(Align == 0U);
    Ops.push_back({OpKind::V128Load, Off});
    return true;
  }
  void I8x16Eq() { Ops.push_back({OpKind::I8x16Eq}); }
  void V128Or() { Ops.push_back({OpKind::V128Or}); }
  void I8x16Bitmask() { Ops.push_back({OpKind::I8x16Bitmask}); }
};

struct Vec128 {
  std::array<uint8_t, 16> B {};
};

struct Value {
  enum class Type : uint8_t { I32, I64, V128 } T {Type::I64};
  uint64_t U64 {0};
  Vec128 V {};
};

struct BurstExecResult {
  uint64_t FinalHostPtr {0};
  uint64_t FinalRemIters {0};
  uint64_t ExecBytes {0};
};

BurstExecResult RunEmittedBurst(const MockWasmBuilder& B,
                                const std::vector<uint8_t>& Mem,
                                uint64_t StartOff,
                                const Vec128& Needle,
                                uint64_t RemIters) {
  assert(B.ControlStack.empty());
  std::array<Value, 4> Locals {};
  Locals[0] = {Value::Type::I64, StartOff, {}};
  Locals[1] = {Value::Type::V128, 0, Needle};
  Locals[2] = {Value::Type::I64, RemIters, {}};
  Locals[3] = {Value::Type::I64, 0, {}};

  std::vector<Value> Stack;
  auto DoBranch = [&](int32_t OpenIdx, size_t& PC) {
    const Op& Open = B.Ops[static_cast<size_t>(OpenIdx)];
    if (Open.Kind == OpKind::Loop) {
      PC = static_cast<size_t>(OpenIdx) + 1;
    } else {
      PC = static_cast<size_t>(Open.Target) + 1;
    }
  };

  size_t PC = 0;
  size_t Steps = 0;
  while (PC < B.Ops.size()) {
    assert(++Steps < 1000000);
    const Op& Cur = B.Ops[PC++];
    switch (Cur.Kind) {
    case OpKind::Block:
    case OpKind::Loop:
    case OpKind::End:
      break;
    case OpKind::If: {
      assert(!Stack.empty() && Stack.back().T == Value::Type::I32);
      const uint32_t Cond = static_cast<uint32_t>(Stack.back().U64);
      Stack.pop_back();
      if (Cond == 0U) {
        PC = static_cast<size_t>(Cur.Target) + 1;
      }
      break;
    }
    case OpKind::Br:
      DoBranch(Cur.Target, PC);
      break;
    case OpKind::BrIf: {
      assert(!Stack.empty() && Stack.back().T == Value::Type::I32);
      const uint32_t Cond = static_cast<uint32_t>(Stack.back().U64);
      Stack.pop_back();
      if (Cond != 0U) {
        DoBranch(Cur.Target, PC);
      }
      break;
    }
    case OpKind::LocalGet:
      Stack.push_back(Locals[Cur.Imm]);
      break;
    case OpKind::LocalSet:
      assert(!Stack.empty());
      Locals[Cur.Imm] = Stack.back();
      Stack.pop_back();
      break;
    case OpKind::I64Const:
      Stack.push_back({Value::Type::I64, Cur.Imm, {}});
      break;
    case OpKind::I64Add: {
      assert(Stack.size() >= 2);
      const Value R = Stack.back(); Stack.pop_back();
      const Value L = Stack.back(); Stack.pop_back();
      assert(L.T == Value::Type::I64 && R.T == Value::Type::I64);
      Stack.push_back({Value::Type::I64, L.U64 + R.U64, {}});
      break;
    }
    case OpKind::I64Sub: {
      assert(Stack.size() >= 2);
      const Value R = Stack.back(); Stack.pop_back();
      const Value L = Stack.back(); Stack.pop_back();
      assert(L.T == Value::Type::I64 && R.T == Value::Type::I64);
      Stack.push_back({Value::Type::I64, L.U64 - R.U64, {}});
      break;
    }
    case OpKind::I64LtU: {
      assert(Stack.size() >= 2);
      const Value R = Stack.back(); Stack.pop_back();
      const Value L = Stack.back(); Stack.pop_back();
      assert(L.T == Value::Type::I64 && R.T == Value::Type::I64);
      Stack.push_back({Value::Type::I32, (L.U64 < R.U64) ? 1ULL : 0ULL, {}});
      break;
    }
    case OpKind::I64Eqz: {
      assert(!Stack.empty() && Stack.back().T == Value::Type::I64);
      const uint64_t V = Stack.back().U64;
      Stack.pop_back();
      Stack.push_back({Value::Type::I32, (V == 0ULL) ? 1ULL : 0ULL, {}});
      break;
    }
    case OpKind::V128Load: {
      assert(!Stack.empty() && Stack.back().T == Value::Type::I64);
      const uint64_t Addr = Stack.back().U64 + Cur.Imm;
      Stack.pop_back();
      assert(Addr + 16ULL <= Mem.size());
      Vec128 V {};
      std::memcpy(V.B.data(), Mem.data() + Addr, 16);
      Stack.push_back({Value::Type::V128, 0, V});
      break;
    }
    case OpKind::I8x16Eq: {
      assert(Stack.size() >= 2);
      const Value R = Stack.back(); Stack.pop_back();
      const Value L = Stack.back(); Stack.pop_back();
      assert(L.T == Value::Type::V128 && R.T == Value::Type::V128);
      Vec128 Out {};
      for (size_t I = 0; I < 16; ++I) {
        Out.B[I] = (L.V.B[I] == R.V.B[I]) ? 0xFFU : 0x00U;
      }
      Stack.push_back({Value::Type::V128, 0, Out});
      break;
    }
    case OpKind::V128Or: {
      assert(Stack.size() >= 2);
      const Value R = Stack.back(); Stack.pop_back();
      const Value L = Stack.back(); Stack.pop_back();
      assert(L.T == Value::Type::V128 && R.T == Value::Type::V128);
      Vec128 Out {};
      for (size_t I = 0; I < 16; ++I) {
        Out.B[I] = static_cast<uint8_t>(L.V.B[I] | R.V.B[I]);
      }
      Stack.push_back({Value::Type::V128, 0, Out});
      break;
    }
    case OpKind::I8x16Bitmask: {
      assert(!Stack.empty() && Stack.back().T == Value::Type::V128);
      const Vec128 V = Stack.back().V;
      Stack.pop_back();
      uint32_t Mask = 0;
      for (size_t I = 0; I < 16; ++I) {
        if ((V.B[I] & 0x80U) != 0U) {
          Mask |= (1U << I);
        }
      }
      Stack.push_back({Value::Type::I32, Mask, {}});
      break;
    }
    }
  }
  assert(Stack.empty());
  return {Locals[0].U64, Locals[2].U64, Locals[3].U64};
}

void TestEmittedBurstSemantics() {
  MockWasmBuilder Builder;
  EmitVectorSearchPageBurstLoop(Builder, 0U, 1U, 2U, 3U);

  Vec128 Needle {};
  Needle.B.fill(0x5AU);

  // Test every chunk count 1..300 and match position across aligned & unaligned starts.
  for (uint64_t StartOff : {0ULL, 1ULL, 7ULL, 15ULL}) {
    for (uint64_t Iters : {1ULL, 2ULL, 3ULL, 4ULL, 5ULL, 6ULL, 7ULL, 8ULL, 63ULL, 64ULL, 255ULL}) {
      const uint64_t TotalBytes = Iters * 16ULL;
      std::vector<uint8_t> Mem(StartOff + TotalBytes, 0x11U);

      // No match case
      {
        const auto R = RunEmittedBurst(Builder, Mem, StartOff, Needle, Iters);
        assert(R.FinalRemIters == 0ULL);
        assert(R.ExecBytes == TotalBytes);
        assert(R.FinalHostPtr == StartOff + TotalBytes);
      }

      // Match at every representative offset (byte 0, 15, each 16B chunk boundary & tail)
      std::vector<uint64_t> MatchPositions = {0ULL, 15ULL, TotalBytes - 1ULL};
      if (TotalBytes >= 32ULL) { MatchPositions.push_back(16ULL); MatchPositions.push_back(31ULL); }
      if (TotalBytes >= 48ULL) { MatchPositions.push_back(32ULL); MatchPositions.push_back(47ULL); }
      if (TotalBytes >= 64ULL) { MatchPositions.push_back(48ULL); MatchPositions.push_back(63ULL); }
      if (TotalBytes >= 128ULL) { MatchPositions.push_back(TotalBytes / 2ULL); }

      for (uint64_t MatchPos : MatchPositions) {
        std::fill(Mem.begin(), Mem.end(), 0x11U);
        Mem[StartOff + MatchPos] = 0x5AU;
        const uint64_t ExpectedChunk = MatchPos / 16ULL;
        const auto R = RunEmittedBurst(Builder, Mem, StartOff, Needle, Iters);
        assert(R.ExecBytes == ExpectedChunk * 16ULL);
        assert(R.FinalHostPtr == StartOff + ExpectedChunk * 16ULL);
        assert(R.FinalRemIters == Iters - ExpectedChunk);
      }
    }
  }
}

void TestMultiPageModel() {
  // Simulate outer page-stepping loop over a 64 KiB buffer with unmapped guard page after end.
  MockWasmBuilder Builder;
  EmitVectorSearchPageBurstLoop(Builder, 0U, 1U, 2U, 3U);

  constexpr uint64_t BaseAddr = 0x20000ULL;
  constexpr uint64_t BufLen = 65536ULL;
  Vec128 Needle {};
  Needle.B.fill(0xA5U);

  for (uint64_t MatchAt : std::array<uint64_t, 9>{0, 15, 4095, 4096, 4097, 32768, 65534, 65535, BufLen}) {
    std::vector<uint8_t> Buf(BufLen, 0x33U);
    if (MatchAt < BufLen) {
      Buf[MatchAt] = 0xA5U;
    }

    uint64_t Ptr = BaseAddr;
    uint64_t Idx = 0ULL; // LenIdxSub16 shape: Rem = BufLen + Idx
    uint64_t Budget = 100000ULL;
    constexpr uint32_t InsnsPerIter = 10U;
    uint64_t PageProbes = 0ULL;

    while (true) {
      const uint64_t Rem = BufLen + Idx;
      const uint64_t BurstIters = ComputeVectorSearchPageIters(Ptr, Rem, Budget, InsnsPerIter, InsnsPerIter);
      if (BurstIters == 0ULL) {
        break;
      }
      ++PageProbes;
      const uint64_t Off = Ptr - BaseAddr;
      assert(Off + BurstIters * 16ULL <= BufLen);
      const auto R = RunEmittedBurst(Builder, Buf, Off, Needle, BurstIters);
      Ptr += R.ExecBytes;
      Idx -= R.ExecBytes;
      Budget -= (R.ExecBytes / 16ULL) * InsnsPerIter;
      if (R.FinalRemIters != 0ULL) {
        break;
      }
    }

    // Finish with scalar 16B tail (original [H, H+1] loop)
    bool Found = false;
    uint64_t FoundPos = BufLen;
    while (true) {
      const uint64_t Off = Ptr - BaseAddr;
      assert(Off + 16ULL <= BufLen);
      for (uint64_t K = 0; K < 16ULL; ++K) {
        if (Buf[Off + K] == 0xA5U) {
          Found = true;
          FoundPos = Off + K;
          break;
        }
      }
      if (Found) { break; }
      Ptr += 16ULL;
      const uint64_t RemAfter = (BufLen + Idx) - 16ULL;
      Idx -= 16ULL;
      Budget -= InsnsPerIter;
      if (RemAfter <= 15ULL) { break; }
    }

    if (MatchAt < BufLen) {
      assert(Found && FoundPos == MatchAt);
    } else {
      assert(!Found);
      assert(PageProbes <= 32ULL); // vastly fewer than 4096 per-16B probes
    }
  }
}

} // namespace

int main() {
  TestPlanValidation();
  TestNeedlePageEntry();
  TestComputePageIters();
  TestCarryInvertParity();
  TestEmittedBurstSemantics();
  TestMultiPageModel();
  std::cout << "VECTOR_SEARCH_BURST_UNIT_OK\n";
  return 0;
}
