// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {

inline constexpr uint32_t kVecSearchStrideBytes = 16U;
inline constexpr uint32_t kVecSearchUnrollChunks = 4U;
inline constexpr uint32_t kVecSearchFastGroupBytes = kVecSearchStrideBytes * kVecSearchUnrollChunks;
inline constexpr uint64_t kVecSearchDefaultPageSize = 4096ULL;

enum class VectorSearchLatchShape : uint8_t {
  LenIdxSub16 = 0, // Rem = Len + Idx; Rem -= 16; Idx -= 16; cmp Rem, 15; ja H
  Countdown = 1,   // Cnt -= 16; cmp Cnt, 15; ja H
  PtrLimit = 2,    // cmp Ptr, Limit; jb/jne H
};

// Pure representation of the unsigned CondClass subset used by search loop backedges.
enum class VectorSearchCond : uint8_t {
  EQ = 0,
  NEQ = 1,
  UGE = 2,
  ULT = 3,
  UGT = 4,
  ULE = 5,
};

// Mirrors IRCompiler.cpp NormalizeDeferredSelfLoopCond carry-invert parity exactly:
// after an odd number of OP_CARRYINVERT ops, ARM64 C is inverted (C_inv = !C_raw),
// so UGT (C_inv && !Z) == !C_raw && !Z == ULT, and ULE (!C_inv || Z) == C_raw || Z == UGE.
constexpr VectorSearchCond NormalizeVectorSearchCarryInvert(VectorSearchCond Cond,
                                                            uint32_t CarryInvertCount) noexcept {
  if ((CarryInvertCount & 1U) == 0U) {
    return Cond;
  }
  switch (Cond) {
  case VectorSearchCond::UGE: return VectorSearchCond::ULT;
  case VectorSearchCond::ULT: return VectorSearchCond::UGE;
  case VectorSearchCond::UGT: return VectorSearchCond::ULT;
  case VectorSearchCond::ULE: return VectorSearchCond::UGE;
  case VectorSearchCond::EQ:
  case VectorSearchCond::NEQ:
    return Cond;
  }
  return Cond;
}

struct VectorSearchBurstPlan {
  VectorSearchLatchShape Shape {VectorSearchLatchShape::LenIdxSub16};
  uint64_t PtrOffsetBytes {0};
  bool NeedleIsConstant {false};
  uint64_t NeedleConstAddr {0};
  bool HasPtrBaseUpdate {false};
  bool HasIdxUpdate {false};
  bool HasCountdownUpdate {false};
  bool PtrLimitIsNeq {false};
  bool ExitCondOnNonZeroMask {false};
  bool LoopBackCondIsStrictAbove15 {false};
  uint32_t StrideBytes {kVecSearchStrideBytes};
  uint32_t UnrollChunks {kVecSearchUnrollChunks};
  uint32_t InsnsPerIter {0};
  uint32_t BudgetReserve {0};
};

constexpr bool ValidateVectorSearchBurstPlan(const VectorSearchBurstPlan& P) noexcept {
  if (P.StrideBytes != kVecSearchStrideBytes || P.UnrollChunks != kVecSearchUnrollChunks) {
    return false;
  }
  if (P.InsnsPerIter == 0U || P.BudgetReserve < P.InsnsPerIter) {
    return false;
  }
  if (!P.HasPtrBaseUpdate || !P.ExitCondOnNonZeroMask || !P.LoopBackCondIsStrictAbove15) {
    return false;
  }
  if (P.NeedleIsConstant && P.NeedleConstAddr > (std::numeric_limits<uint64_t>::max() - kVecSearchStrideBytes)) {
    return false;
  }
  switch (P.Shape) {
  case VectorSearchLatchShape::LenIdxSub16:
    return P.HasIdxUpdate && !P.HasCountdownUpdate;
  case VectorSearchLatchShape::Countdown:
    return P.HasCountdownUpdate && !P.HasIdxUpdate;
  case VectorSearchLatchShape::PtrLimit:
    return !P.HasIdxUpdate && !P.HasCountdownUpdate;
  }
  return false;
}

// Strict single-page read authorization check (PermRead == 1, live epoch, zero cross-page overflow).
// Unsigned subtraction (Addr - GuestPage) safely rejects Addr < GuestPage and wraparound.
constexpr bool CheckNeedlePageEntry(uint64_t NeedleAddr,
                                    uint64_t GuestPage,
                                    uint32_t Perms,
                                    uint32_t EntryEpoch,
                                    uint32_t CurrentEpoch,
                                    uint64_t PageSize = kVecSearchDefaultPageSize,
                                    uint64_t WidthBytes = kVecSearchStrideBytes) noexcept {
  if (PageSize < WidthBytes || WidthBytes == 0ULL) {
    return false;
  }
  if ((Perms & 1U) != 1U || EntryEpoch != CurrentEpoch) {
    return false;
  }
  return (NeedleAddr - GuestPage) <= (PageSize - WidthBytes);
}

// Compute the safe number of 16-byte iterations to execute within the current page
// while always reserving at least 1 tail iteration and at least BudgetReserve guest
// instructions for the original [H, H+1] loop (exact flags, match exit, and #PF precision).
constexpr uint64_t ComputeVectorSearchPageIters(uint64_t EffPtr,
                                                uint64_t RemBytes,
                                                uint64_t Budget,
                                                uint32_t InsnsPerIter,
                                                uint32_t BudgetReserve,
                                                uint64_t PageSize = kVecSearchDefaultPageSize) noexcept {
  if (InsnsPerIter == 0U || BudgetReserve < InsnsPerIter || PageSize < (kVecSearchStrideBytes * 2ULL) ||
      (PageSize & (PageSize - 1ULL)) != 0ULL) {
    return 0ULL;
  }
  if (Budget < BudgetReserve) {
    return 0ULL;
  }
  const uint64_t PageAvailBytes = PageSize - (EffPtr & (PageSize - 1ULL));
  const uint64_t PageIters = PageAvailBytes / kVecSearchStrideBytes;
  const uint64_t RemIters = RemBytes / kVecSearchStrideBytes;
  const uint64_t MaxNoTail = std::min(PageIters, RemIters);
  if (MaxNoTail < 2ULL) {
    return 0ULL;
  }
  const uint64_t BudgetIters = (Budget - BudgetReserve) / static_cast<uint64_t>(InsnsPerIter);
  return std::min<uint64_t>(MaxNoTail - uint64_t {1}, BudgetIters);
}

// Emit a 4x-unrolled 64B/iter inner SIMD search loop followed by a 16B/iter tail loop.
//
// Preconditions:
//   - HostPtrLocal (i64): mapped readable host pointer covering RemItersLocal * 16 bytes
//   - NeedleVecLocal (v128): hoisted loop-invariant 16-byte needle vector
//   - RemItersLocal (i64): >= 1 iterations remaining in this page chunk
//   - ExecBytesLocal (i64): initialized to 0 before entry
//
// Postconditions:
//   - ExecBytesLocal is an exact multiple of 16 bytes executed with zero match.
//   - If RemItersLocal != 0: a match exists in the 16-byte chunk at HostPtrLocal
//     (exact chunk after cold 3-way refinement on a 64B-group hit).
//   - If RemItersLocal == 0: all input iterations completed with zero match.
template <typename WasmBuilder>
void EmitVectorSearchPageBurstLoop(WasmBuilder& F,
                                   uint32_t HostPtrLocal,
                                   uint32_t NeedleVecLocal,
                                   uint32_t RemItersLocal,
                                   uint32_t ExecBytesLocal) {
  auto EmitChunkEq = [&](uint64_t ByteOff) {
    F.LocalGet(HostPtrLocal);
    (void)F.V128Load(ByteOff, 0U);
    F.LocalGet(NeedleVecLocal);
    F.I8x16Eq();
  };
  auto EmitAdvance = [&](int64_t Bytes, int64_t Iters) {
    F.LocalGet(HostPtrLocal);
    F.I64Const(Bytes);
    F.I64Add();
    F.LocalSet(HostPtrLocal);

    F.LocalGet(ExecBytesLocal);
    F.I64Const(Bytes);
    F.I64Add();
    F.LocalSet(ExecBytesLocal);

    F.LocalGet(RemItersLocal);
    F.I64Const(Iters);
    F.I64Sub();
    F.LocalSet(RemItersLocal);
  };

  // Control stack:
  //   block $match_exit
  //     block $fast_done
  //       loop $fast64
  (void)F.Block(); // $match_exit
  (void)F.Block(); // $fast_done
  F.Loop();        // $fast64

  // If RemIters < 4, fall out to $tail16.
  F.LocalGet(RemItersLocal);
  F.I64Const(static_cast<int64_t>(kVecSearchUnrollChunks));
  F.I64LtU();
  (void)F.BrIf(1U); // -> $fast_done

  // Check 4 consecutive 16B chunks using v128.or + i8x16.bitmask.
  // i8x16.eq produces 0xFF or 0x00 per lane, so bitmask(or(...)) != 0 iff any byte matched.
  EmitChunkEq(0U);
  EmitChunkEq(16U);
  F.V128Or();
  EmitChunkEq(32U);
  F.V128Or();
  EmitChunkEq(48U);
  F.V128Or();
  F.I8x16Bitmask();
  F.IfUnlikely();
    // Cold refinement: pin ExecBytes/HostPtr/RemIters to the exact first matching 16B chunk
    // so the original [H, H+1] loop executes at most 1 iteration on match exit.
    EmitChunkEq(0U);
    F.I8x16Bitmask();
    (void)F.BrIf(3U); // chunk 0 matched -> $match_exit (inside If(0) / Loop(1) / Block(2) / Block(3))

    EmitAdvance(16, 1);
    EmitChunkEq(0U);
    F.I8x16Bitmask();
    (void)F.BrIf(3U); // chunk 1 matched -> $match_exit

    EmitAdvance(16, 1);
    EmitChunkEq(0U);
    F.I8x16Bitmask();
    (void)F.BrIf(3U); // chunk 2 matched -> $match_exit

    EmitAdvance(16, 1);
    (void)F.Br(3U);   // chunk 3 must match -> $match_exit
  F.End();

  EmitAdvance(static_cast<int64_t>(kVecSearchFastGroupBytes), static_cast<int64_t>(kVecSearchUnrollChunks));
  (void)F.Br(0U); // -> $fast64
  F.End();        // end $fast64
  F.End();        // end $fast_done

  // Control stack:
  //   block $match_exit (depth 1)
  //     loop $tail16  (depth 0)
  F.Loop(); // $tail16
  F.LocalGet(RemItersLocal);
  F.I64Eqz();
  (void)F.BrIf(1U); // no match in all RemIters -> $match_exit

  EmitChunkEq(0U);
  F.I8x16Bitmask();
  (void)F.BrIf(1U); // match in this exact 16B chunk -> $match_exit

  EmitAdvance(static_cast<int64_t>(kVecSearchStrideBytes), 1);
  (void)F.Br(0U); // -> $tail16
  F.End();        // end $tail16
  F.End();        // end $match_exit
}

} // namespace FEXCore::CPU::Wasm64
