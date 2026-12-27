// SPDX-License-Identifier: MIT
// Z2 W336: Dual-stream contiguous 16B vector-copy (N-load + N-store, N in [2, 4])
// fast-path planner, invariant validator, and burst-loop emitter helper.
//
// Strictly preserves all 5 architectural invariants:
//   1. Independent src read-perm & dst write-perm page checks (read NEVER grants
//      write; cross-page [base+0..Stride) returns 0 -> exact per-op slow path).
//   2. 16-byte alignment (#GP before #PF for MOVDQA/MOVAPS/MOVAPD).
//   3. Exact fault order & committed progress (zero speculative stores before all
//      N loads succeed; faulting store #k leaves stores #0..k-1 committed).
//   4. Exact XMM0..N-1 final state (all loads execute before stores each iteration).
//   5. Exact aliasing/overlap & SMC write invalidation (sequential per-iteration
//      load-all-then-store-all matches forward/backward/in-window overlap byte-for-byte;
//      SMC-protected code pages clear MruWritePage and fall back to slow path).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

inline constexpr uint64_t kDualStreamPageSize = 4096ULL;
inline constexpr uint64_t kDualStreamPageMask = kDualStreamPageSize - 1ULL;
inline constexpr uint32_t kDualStreamVecWidth = 16U;
inline constexpr uint32_t kDualStreamMaxOps = 8U;

struct DualStreamVectorTransfer {
  uint32_t Offset {0};
  uint32_t XmmReg {0};
  bool RequireAlign16 {true};
};

struct DualStreamVectorCopyPlan {
  uint32_t NumOps {0};            // 2..8 contiguous 16B transfers per direction
  uint32_t StrideBytes {0};       // 16 * NumOps (32..128)
  uint32_t InsnsPerIter {0};      // exact guest instruction count per iteration (for budget)
  uint32_t SrcBaseLocal {UINT32_MAX};
  uint32_t DstBaseLocal {UINT32_MAX};
  uint32_t CountLocal {UINT32_MAX};
  int64_t SrcBaseOffset {0};      // constant byte displacement added to SrcBaseLocal (e.g. +16, -16)
  int64_t DstBaseOffset {0};      // constant byte displacement added to DstBaseLocal (e.g. +16, -16)
  int64_t StepSign {1};           // +1 forward (+Stride), -1 backward (-Stride)
  bool RequireSrcAlign16 {true};
  bool RequireDstAlign16 {true};
  bool HasCallOrBranch {false};
  bool ClobbersBaseOrCountBeforeBackedge {false};
  bool UsesExactSubZeroLoop {true}; // exact loop termination condition verified by scanner
  std::array<DualStreamVectorTransfer, kDualStreamMaxOps> Loads {};
  std::array<DualStreamVectorTransfer, kDualStreamMaxOps> Stores {};
};

struct DualStreamBurstResult {
  uint64_t Iters {0};
  bool ExactCountZeroExit {false}; // true => final sub cnt, Stride yielded ZF=1,PF=1,CF=SF=OF=0
};

// Validates structural safety of a candidate dual-stream contiguous vector-copy self-loop.
[[nodiscard]] constexpr bool ValidateDualStreamVectorCopyPlan(const DualStreamVectorCopyPlan& P) noexcept {
  if (P.NumOps < 2U || P.NumOps > kDualStreamMaxOps) {
    return false;
  }
  if (P.StrideBytes != P.NumOps * kDualStreamVecWidth) {
    return false;
  }
  if (P.StepSign != 1 && P.StepSign != -1) {
    return false;
  }
  if (P.InsnsPerIter == 0U || !P.UsesExactSubZeroLoop) {
    return false;
  }
  if (P.HasCallOrBranch || P.ClobbersBaseOrCountBeforeBackedge) {
    return false;
  }
  if (P.SrcBaseLocal == UINT32_MAX || P.DstBaseLocal == UINT32_MAX || P.CountLocal == UINT32_MAX) {
    return false;
  }
  if (P.SrcBaseLocal == P.CountLocal || P.DstBaseLocal == P.CountLocal || P.SrcBaseLocal == P.DstBaseLocal) {
    return false;
  }
  // Verify contiguous relative offsets [0, 16, ..., 16*(N-1)], distinct load target XMMs,
  // and exact 1:1 register forwarding from loads[i] -> stores[i].
  uint32_t SeenXmmMask = 0U;
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    const uint32_t ExpectedOff = I * kDualStreamVecWidth;
    if (P.Loads[I].Offset != ExpectedOff || P.Stores[I].Offset != ExpectedOff) {
      return false;
    }
    if (P.Loads[I].XmmReg >= 16U || P.Stores[I].XmmReg != P.Loads[I].XmmReg) {
      return false;
    }
    const uint32_t Bit = 1U << P.Loads[I].XmmReg;
    if ((SeenXmmMask & Bit) != 0U) {
      // Duplicate destination XMM would overwrite an unread lane before stores.
      return false;
    }
    SeenXmmMask |= Bit;
  }
  return true;
}

// Pure, overflow-free burst iteration count calculator.
// Returns Iters == 0 whenever ANY safety check misses (caller MUST fall back
// to the exact per-op slow path preserving #GP-before-#PF, partial store commit,
// and exact RIP/RFLAGS).
[[nodiscard]] constexpr DualStreamBurstResult ComputeDualStreamBurstIters(
  uint64_t SrcVA,
  uint64_t DstVA,
  uint64_t CountBytes,
  uint64_t BudgetInsns,
  uint32_t StrideBytes,
  uint32_t InsnsPerIter,
  uint64_t MruReadPage,
  uint64_t MruWritePage,
  bool RequireSrcAlign16,
  bool RequireDstAlign16,
  int64_t SrcBaseOffset = 0,
  int64_t DstBaseOffset = 0,
  int64_t StepSign = 1) noexcept {
  if (StrideBytes < (2U * kDualStreamVecWidth) || StrideBytes > (kDualStreamMaxOps * kDualStreamVecWidth) ||
      (StrideBytes % kDualStreamVecWidth) != 0U) {
    return {};
  }
  if (StepSign != 1 && StepSign != -1) {
    return {};
  }
  if (InsnsPerIter == 0U || CountBytes < static_cast<uint64_t>(StrideBytes) * 2ULL) {
    return {};
  }
  // Exact `sub rcx, Stride; jnz loop` only terminates cleanly when Count is a
  // positive exact multiple of Stride; otherwise it wraps modulo 2^64.
  if ((CountBytes % StrideBytes) != 0ULL) {
    return {};
  }
  const uint64_t EffSrc = SrcVA + static_cast<uint64_t>(SrcBaseOffset);
  const uint64_t EffDst = DstVA + static_cast<uint64_t>(DstBaseOffset);
  // Reject 64-bit wraparound/underflow and page-0 effective addresses before
  // alignment or MRU page-range checks (matches VectorFillBurst.h:98-99).
  if ((SrcBaseOffset > 0 && EffSrc < SrcVA) || (SrcBaseOffset < 0 && EffSrc > SrcVA) ||
      EffSrc < kDualStreamPageSize) {
    return {};
  }
  if ((DstBaseOffset > 0 && EffDst < DstVA) || (DstBaseOffset < 0 && EffDst > DstVA) ||
      EffDst < kDualStreamPageSize) {
    return {};
  }
  // Invariant 2: 16B alignment check BEFORE any memory access (#GP before #PF).
  if (RequireSrcAlign16 && (EffSrc & 15ULL) != 0ULL) {
    return {};
  }
  if (RequireDstAlign16 && (EffDst & 15ULL) != 0ULL) {
    return {};
  }
  // Invariant 1 & 5: strictly independent src read-perm & dst write-perm page proof.
  // A valid MruReadPage NEVER satisfies MruWritePage, and SMC-protected code pages
  // keep MruWritePage cleared (0) so writes miss into the slow path.
  if (MruReadPage == 0ULL || MruWritePage == 0ULL) {
    return {};
  }
  if ((MruReadPage & kDualStreamPageMask) != 0ULL || (MruWritePage & kDualStreamPageMask) != 0ULL) {
    return {};
  }
  const uint64_t MaxStartOff = kDualStreamPageSize - static_cast<uint64_t>(StrideBytes);
  if ((EffSrc - MruReadPage) > MaxStartOff || (EffDst - MruWritePage) > MaxStartOff) {
    return {};
  }
  uint64_t SrcItersInPage = 0ULL;
  uint64_t DstItersInPage = 0ULL;
  if (StepSign == 1) {
    SrcItersInPage = (kDualStreamPageSize - (EffSrc & kDualStreamPageMask)) / StrideBytes;
    DstItersInPage = (kDualStreamPageSize - (EffDst & kDualStreamPageMask)) / StrideBytes;
  } else {
    const uint64_t SrcOff = EffSrc & kDualStreamPageMask;
    const uint64_t DstOff = EffDst & kDualStreamPageMask;
    if (SrcOff + StrideBytes > kDualStreamPageSize || DstOff + StrideBytes > kDualStreamPageSize) {
      return {};
    }
    SrcItersInPage = (SrcOff / StrideBytes) + 1ULL;
    DstItersInPage = (DstOff / StrideBytes) + 1ULL;
  }
  const uint64_t CountIters = CountBytes / StrideBytes;
  const uint64_t BudgetIters = BudgetInsns / InsnsPerIter;
  if (SrcItersInPage < 2ULL || DstItersInPage < 2ULL || BudgetIters < 2ULL) {
    return {};
  }
  const uint64_t Iters = std::min({CountIters, SrcItersInPage, DstItersInPage, BudgetIters});
  if (Iters < 2ULL) {
    return {};
  }
  if (StepSign == -1) {
    const uint64_t BackSpan = (Iters - 1ULL) * static_cast<uint64_t>(StrideBytes);
    const uint64_t LowSrc = EffSrc - BackSpan;
    const uint64_t LowDst = EffDst - BackSpan;
    const uint64_t MaxLowOff = kDualStreamPageSize - (Iters * static_cast<uint64_t>(StrideBytes));
    if ((LowSrc - MruReadPage) > MaxLowOff || (LowDst - MruWritePage) > MaxLowOff) {
      return {};
    }
  }
  return DualStreamBurstResult {Iters, Iters == CountIters};
}

// Checks whether two resolved linear-memory host ranges [HostSrc, +BurstBytes)
// and [HostDst, +BurstBytes) overlap (catches distinct guest VAs aliasing the
// same physical host page). Note: EmitDualStreamBurstLoop executes strictly
// sequentially load-all-then-store-all per iteration, so even overlapping or
// aliased physical ranges remain 100% byte-for-byte exact.
[[nodiscard]] constexpr bool DualStreamHostRangesOverlap(
  uint64_t HostSrc,
  uint64_t HostDst,
  uint64_t BurstBytes) noexcept {
  if (BurstBytes == 0ULL) {
    return false;
  }
  const uint64_t Diff = (HostDst >= HostSrc) ? (HostDst - HostSrc) : (HostSrc - HostDst);
  return Diff < BurstBytes;
}

// Overflow-free wasm32 linear-memory bounds proof: verifies [HostPtr, +BurstBytes)
// stays strictly within the 4 GiB address space (no 32-bit wrap).
[[nodiscard]] constexpr bool DualStreamWasm32RangeSafe(
  uint64_t HostPtr,
  uint64_t BurstBytes) noexcept {
  constexpr uint64_t kWasm32Limit = 0x100000000ULL;
  if (BurstBytes == 0ULL || HostPtr > kWasm32Limit) {
    return false;
  }
  return BurstBytes <= (kWasm32Limit - HostPtr);
}

// Dead-RIP elision check for EmitMode::Fast proven-fault-free dual-stream spans.
// Because Emit64BitSpanProbe already validated alignment, single-page bounds,
// and exact Read/Write permissions for every op inside the span, per-op
// LocalSet(WasmActiveGuestRIPLocal) stores are dead inside the fast arm and can
// be flushed once on exit.
[[nodiscard]] constexpr bool CanElideDeadGuestRIPInFastSpan(
  bool InFastSpan,
  bool CheckTF,
  bool HasFaultingHelperCall) noexcept {
  return InFastSpan && !CheckTF && !HasFaultingHelperCall;
}

// Zero-branch inner burst emitter operating against any Wasm builder interface
// providing: Loop(), End(), LocalGet(u32), LocalSet(u32), LocalTee(u32),
// I64Const(i64), I64Add(), I64Sub(), I64Eqz(), I32Eqz(), BrIf(u32),
// V128Load(u32 off, u32 align), V128Store(u32 off, u32 align).
// Emits ZERO TLB checks, ZERO alignment checks, ZERO RIP writes, and ZERO NZCV
// flag computations inside the inner burst loop.
template <typename WasmBuilder>
void EmitDualStreamBurstLoop(
  WasmBuilder& F,
  const DualStreamVectorCopyPlan& P,
  uint32_t HostSrcLocal,
  uint32_t HostDstLocal,
  uint32_t RemItersLocal,
  const std::array<uint32_t, kDualStreamMaxOps>& VecTmpLocals) {
  F.Loop();
  // Phase 1: ALL N loads complete into v128 locals before ANY store writes
  // (preserves in-window overlap dst in [src, src + Stride) and exact XMM state).
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    F.LocalGet(HostSrcLocal);
    (void)F.V128Load(P.Loads[I].Offset, 0U);
    F.LocalSet(VecTmpLocals[I]);
  }
  // Phase 2: ALL N stores commit sequentially.
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    F.LocalGet(HostDstLocal);
    F.LocalGet(VecTmpLocals[I]);
    (void)F.V128Store(P.Stores[I].Offset, 0U);
  }
  F.LocalGet(HostSrcLocal);
  F.I64Const(static_cast<int64_t>(P.StrideBytes));
  if (P.StepSign == -1) {
    F.I64Sub();
  } else {
    F.I64Add();
  }
  F.LocalSet(HostSrcLocal);

  F.LocalGet(HostDstLocal);
  F.I64Const(static_cast<int64_t>(P.StrideBytes));
  if (P.StepSign == -1) {
    F.I64Sub();
  } else {
    F.I64Add();
  }
  F.LocalSet(HostDstLocal);

  F.LocalGet(RemItersLocal);
  F.I64Const(1);
  F.I64Sub();
  F.LocalTee(RemItersLocal);
  F.I64Eqz();
  F.I32Eqz();
  (void)F.BrIf(0U);
  F.End();
}

} // namespace FEXCore::CPU::Wasm64
