// SPDX-License-Identifier: MIT
// Z2 W349: Single-stream contiguous 16B SIMD vector-fill (N stores, N in [2, 4],
// loop-invariant XMM source(s), aligned MOVDQA/MOVAPS/MOVAPD or unaligned
// MOVDQU/MOVUPS/MOVUPD) fast-path planner, invariant validator, and burst emitter.
//
// Strictly preserves all architectural invariants:
//   1. Independent pure-store write-perm page check: (Perms & 2) == 2 &&
//      EntryEpoch == CurrentEpoch (accepts Perms=2 W-only & Perms=3 RW; rejects
//      Perms=0 evicted/SMC, Perms=1 RO/RX/SMC, dirty-tracked, stale epoch,
//      Addr < 4096, and cross-page spans). Never weakens RMW ProbeWriteSpan.
//   2. Exact 16B alignment check (#GP before #PF) ONLY when RequireDstAlign16
//      is true (MOVDQA/MOVAPS/MOVAPD). Unaligned MOVDQU/MOVUPS/MOVUPD never
//      raise a spurious #GP.
//   3. Exact budget accounting & >= 1 exact tail iteration leaving final RFLAGS
//      (NZCV/PF/AF), dst/cnt/idx, and fault/IRQ RIP verbatim from the body.
//   4. Zero-mutation fallback to exact per-op path on any miss.
//   5. Loop-invariant XMM sources strictly verified unmodified inside the loop.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

inline constexpr uint64_t kVecFillPageSize = 4096ULL;
inline constexpr uint64_t kVecFillPageMask = kVecFillPageSize - 1ULL;
inline constexpr uint32_t kVecFillWidth = 16U;
inline constexpr uint32_t kVecFillMaxOps = 4U;

struct VectorFillStore {
  uint32_t Offset {0};
  uint32_t XmmLocal {UINT32_MAX};
};

struct VectorFillBurstPlan {
  uint32_t NumOps {0};       // 2..4 contiguous 16B stores (32, 48, or 64 B)
  uint32_t StrideBytes {0};  // 16 * NumOps
  uint32_t InsnsPerIter {0}; // exact guest insn count per iteration
  uint32_t DstBaseLocal {UINT32_MAX};
  uint32_t CtrlLocal {UINT32_MAX};
  int32_t DstBaseOffset {0}; // Signed offset from DstBaseLocal to first 16B store (e.g. +8 for py_xmm_fill_0x1a98d8)
  bool RequireDstAlign16 {false};
  bool HasLoadOrCallOrBranch {false};
  bool MutatesSourceXmm {false};
  std::array<VectorFillStore, kVecFillMaxOps> Stores {};
};

[[nodiscard]] constexpr bool ValidateVectorFillBurstPlan(const VectorFillBurstPlan& P) noexcept {
  if (P.NumOps < 2U || P.NumOps > kVecFillMaxOps) {
    return false;
  }
  if (P.StrideBytes != P.NumOps * kVecFillWidth) {
    return false;
  }
  if (P.InsnsPerIter == 0U || P.HasLoadOrCallOrBranch || P.MutatesSourceXmm) {
    return false;
  }
  if (P.DstBaseLocal == UINT32_MAX || P.CtrlLocal == UINT32_MAX) {
    return false;
  }
  if (P.DstBaseOffset < -128 || P.DstBaseOffset > 128) {
    return false;
  }
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    if (P.Stores[I].Offset != I * kVecFillWidth || P.Stores[I].XmmLocal == UINT32_MAX) {
      return false;
    }
  }
  return true;
}

// Pure overflow-free burst iteration calculator for single-stream SIMD fill.
// Leaves >= 1 exact tail iteration (returns Iters = MaxIters - 1 when MaxIters >= 2,
// else 0 -> fall back cleanly to the exact per-op path).
[[nodiscard]] constexpr uint64_t ComputeVectorFillBurstIters(
  uint64_t DstVA,
  uint64_t RemBytes,
  uint64_t BudgetInsns,
  uint32_t StrideBytes,
  uint32_t InsnsPerIter,
  uint64_t EntryGuestPage,
  uint64_t EntryPermsEpoch,
  uint64_t SeqReadTag,
  bool RequireDstAlign16,
  bool NeedExactMultiple,
  int32_t DstBaseOffset = 0) noexcept {
  if (StrideBytes != 32U && StrideBytes != 48U && StrideBytes != 64U) {
    return 0ULL;
  }
  if (InsnsPerIter == 0U || RemBytes < static_cast<uint64_t>(StrideBytes) * 2ULL ||
      RemBytes >= 0x10000000ULL) {
    return 0ULL;
  }
  if (NeedExactMultiple && (RemBytes % StrideBytes) != 0ULL) {
    return 0ULL;
  }
  // Z2 W372: Shift DstVA by signed DstBaseOffset with strict overflow/underflow guards.
  if (DstBaseOffset < -128 || DstBaseOffset > 128) {
    return 0ULL;
  }
  const uint64_t EffDstVA = (DstBaseOffset >= 0)
    ? (DstVA + static_cast<uint64_t>(DstBaseOffset))
    : (DstVA - static_cast<uint64_t>(-static_cast<int64_t>(DstBaseOffset)));
  if ((DstBaseOffset > 0 && EffDstVA < DstVA) || (DstBaseOffset < 0 && EffDstVA > DstVA) ||
      EffDstVA < kVecFillPageSize) {
    return 0ULL;
  }
  // Invariant 2: 16B alignment check BEFORE any probe/access (#GP before #PF).
  if (RequireDstAlign16 && (EffDstVA & 15ULL) != 0ULL) {
    return 0ULL;
  }
  // Invariant 1: pure-store write-perm + live epoch check (Perms & 2 == 2).
  constexpr uint64_t kEpochMask = 0xffffffff00000000ULL;
  if ((EntryPermsEpoch & (kEpochMask | 2ULL)) != (SeqReadTag ^ 3ULL)) {
    return 0ULL;
  }
  if (EntryGuestPage == 0ULL || (EntryGuestPage & kVecFillPageMask) != 0ULL) {
    return 0ULL;
  }
  const uint64_t MaxStartOff = kVecFillPageSize - static_cast<uint64_t>(StrideBytes);
  if ((EffDstVA - EntryGuestPage) > MaxStartOff) {
    return 0ULL;
  }
  const uint64_t DstItersInPage = (kVecFillPageSize - (EffDstVA & kVecFillPageMask)) / StrideBytes;
  const uint64_t RemIters = RemBytes / StrideBytes;
  const uint64_t BudgetIters = BudgetInsns / InsnsPerIter;
  const uint64_t MaxIters = std::min<uint64_t>({DstItersInPage, RemIters, BudgetIters});
  if (MaxIters < 2ULL) {
    return 0ULL;
  }
  return MaxIters - 1ULL; // Always reserve >= 1 exact tail iteration
}

// Zero-check inner single-stream SIMD fill loop emitter.
// Emits ZERO TLB checks, ZERO alignment checks, ZERO RIP writes, and ZERO NZCV ops.
template <typename WasmBuilder>
void EmitVectorFillBurstLoop(
  WasmBuilder& F,
  const VectorFillBurstPlan& P,
  uint32_t HostDstLocal,
  uint32_t RemItersLocal) {
  F.Loop();
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    F.LocalGet(HostDstLocal);
    F.LocalGet(P.Stores[I].XmmLocal);
    (void)F.V128Store(P.Stores[I].Offset, 0U);
  }
  F.LocalGet(HostDstLocal);
  F.I64Const(static_cast<int64_t>(P.StrideBytes));
  F.I64Add();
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
