// SPDX-License-Identifier: MIT
// Z2 W350: Multi-stream contiguous 16B integer/bitwise SIMD vector arithmetic
// burst planner, invariant validator, and zero-check inner loop emitter.
//
// Supported exact bit-identical operations (elementwise i128, no FP/MXCSR):
//   VAdd{1,2,4,8}, VSub{1,2,4,8}, VAnd, VOr, VXor, VAndN (v1 & ~v2), VOrN (v1 | ~v2).
//
// Two modes with STRICT permission separation:
//   - Rmw2Stream (`dst[i] = dst[i] op src[i]`):
//       `src` requires Read (Perms & 1 == 1),
//       `dst` MUST require strict Read|Write (Perms & 3 == 3, via ProbeWriteSpan;
//       rejects W-only Perms=2, RO Perms=1, evicted/SMC Perms=0, stale epoch!).
//   - PureStore3Stream (`dst[i] = srcA[i] op srcB[i]`, zero reads from dst):
//       `srcA`, `srcB` independently require Read (Perms & 1 == 1),
//       `dst` uses inline pure-store Write (Perms & 2 == 2; accepts Perms=2 & 3,
//       rejects RO Perms=1, evicted/SMC Perms=0, dirty-tracked, stale epoch!).
//
// Preserves exact per-stream alignment (#GP-before-#PF only when required by
// that stream's instructions), exact load-all -> compute-all -> store-all order
// per iteration (exact overlap/aliasing & XMM state), 4096 - Stride page bound,
// >= 1 exact tail iteration, budget/IRQ, exact final RFLAGS, and zero-mutation
// fallback on any miss.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

inline constexpr uint64_t kVecArithPageSize = 4096ULL;
inline constexpr uint64_t kVecArithPageMask = kVecArithPageSize - 1ULL;
inline constexpr uint32_t kVecArithWidth = 16U;
inline constexpr uint32_t kVecArithMaxOps = 4U;

enum class VectorArithMode : uint8_t {
  Rmw2Stream = 0,       // dst[i] = dst[i] op src[i]   -> dst MUST be RW (perm & 3 == 3)!
  PureStore3Stream = 1, // dst[i] = srcA[i] op srcB[i] -> dst pure-store (perm & 2 == 2)
};

enum class VectorArithOpKind : uint8_t {
  VAdd = 0,
  VSub,
  VAnd,
  VOr,
  VXor,
  VAndN, // v1 & ~v2
  VOrN,  // v1 | ~v2
};

struct VectorArithLane {
  uint32_t Offset {0};
  uint32_t Src1XmmLocal {UINT32_MAX}; // dst[i] (RMW) or srcA[i] (PureStore3)
  uint32_t Src2XmmLocal {UINT32_MAX}; // src[i] (RMW) or srcB[i] (PureStore3)
  uint32_t OutXmmLocal {UINT32_MAX};
  VectorArithOpKind Op {VectorArithOpKind::VAdd};
  uint8_t ElemBytes {4}; // 1, 2, 4, or 8 for VAdd/VSub; ignored for bitwise
};

struct VectorArithBurstPlan {
  VectorArithMode Mode {VectorArithMode::Rmw2Stream};
  uint32_t NumOps {0};       // 2..4 contiguous 16B transfers per stream
  uint32_t StrideBytes {0};  // 16 * NumOps (32, 48, or 64)
  uint32_t InsnsPerIter {0};
  uint32_t SrcAAlignMask {0}; // 15 for MOVDQA/MOVAPS, 0 for MOVDQU/MOVUPS
  uint32_t SrcBAlignMask {0}; // used only in PureStore3Stream
  uint32_t DstAlignMask {0};
  bool HasCallOrBranch {false};
  std::array<VectorArithLane, kVecArithMaxOps> Lanes {};
};

[[nodiscard]] constexpr bool IsValidVectorArithElemBytes(VectorArithOpKind Op, uint8_t ElemBytes) noexcept {
  if (Op == VectorArithOpKind::VAdd || Op == VectorArithOpKind::VSub) {
    return ElemBytes == 1U || ElemBytes == 2U || ElemBytes == 4U || ElemBytes == 8U;
  }
  return true;
}

[[nodiscard]] constexpr bool ValidateVectorArithBurstPlan(const VectorArithBurstPlan& P) noexcept {
  if (P.NumOps < 2U || P.NumOps > kVecArithMaxOps || P.StrideBytes != P.NumOps * kVecArithWidth) {
    return false;
  }
  if (P.InsnsPerIter == 0U || P.HasCallOrBranch) {
    return false;
  }
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    const auto& L = P.Lanes[I];
    if (L.Offset != I * kVecArithWidth ||
        L.Src1XmmLocal == UINT32_MAX || L.Src2XmmLocal == UINT32_MAX || L.OutXmmLocal == UINT32_MAX) {
      return false;
    }
    if (!IsValidVectorArithElemBytes(L.Op, L.ElemBytes)) {
      return false;
    }
    // Phase 1 loads both operands before Phase 2 computes; forbid same-lane source aliasing.
    if (L.Src1XmmLocal == L.Src2XmmLocal) {
      return false;
    }
    for (uint32_t J = 0; J < I; ++J) {
      // Prevent clobbering an earlier lane's still-live XMM output.
      if (L.OutXmmLocal == P.Lanes[J].OutXmmLocal) {
        return false;
      }
      // Prevent Phase 1 loads from overwriting an earlier lane's unread source operand.
      if (L.Src1XmmLocal == P.Lanes[J].Src1XmmLocal || L.Src1XmmLocal == P.Lanes[J].Src2XmmLocal ||
          L.Src2XmmLocal == P.Lanes[J].Src1XmmLocal || L.Src2XmmLocal == P.Lanes[J].Src2XmmLocal) {
        return false;
      }
      // Prevent a later load overwriting an earlier lane's output register before Phase 3 store.
      if (L.Src1XmmLocal == P.Lanes[J].OutXmmLocal || L.Src2XmmLocal == P.Lanes[J].OutXmmLocal) {
        return false;
      }
    }
  }
  return true;
}

// Pure overflow-free permission + alignment + page + budget calculator.
// Strictly enforces Perms & 3 == 3 for Rmw2Stream dst and Perms & 2 == 2 for PureStore3Stream dst.
[[nodiscard]] constexpr uint64_t ComputeVectorArithBurstIters(
  VectorArithMode Mode,
  uint64_t SrcAVA,
  uint64_t SrcBVA, // ignored for Rmw2Stream
  uint64_t DstVA,
  uint64_t RemBytes,
  uint64_t BudgetInsns,
  uint32_t StrideBytes,
  uint32_t InsnsPerIter,
  uint64_t SrcAPage, uint64_t SrcAPermsEp,
  uint64_t SrcBPage, uint64_t SrcBPermsEp,
  uint64_t DstPage,  uint64_t DstPermsEp,
  uint64_t SeqReadTag,
  uint32_t SrcAAlignMask,
  uint32_t SrcBAlignMask,
  uint32_t DstAlignMask,
  bool NeedExactMultiple) noexcept {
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
  // Invariant 2: per-stream alignment checks BEFORE any probe/access (#GP before #PF).
  if ((SrcAVA & SrcAAlignMask) != 0ULL || (DstVA & DstAlignMask) != 0ULL) {
    return 0ULL;
  }
  if (Mode == VectorArithMode::PureStore3Stream && (SrcBVA & SrcBAlignMask) != 0ULL) {
    return 0ULL;
  }
  constexpr uint64_t kEpochMask = 0xffffffff00000000ULL;
  const uint64_t MaxStartOff = kVecArithPageSize - static_cast<uint64_t>(StrideBytes);
  auto CheckPage = [&](uint64_t VA, uint64_t Page, uint64_t PermsEp, uint64_t NeedMask, uint64_t ExpectTag) noexcept {
    if (Page == 0ULL || (Page & kVecArithPageMask) != 0ULL) return false;
    if ((PermsEp & (kEpochMask | NeedMask)) != ExpectTag) return false;
    return (VA - Page) <= MaxStartOff;
  };
  // srcA: Read (1)
  if (!CheckPage(SrcAVA, SrcAPage, SrcAPermsEp, 1ULL, SeqReadTag)) {
    return 0ULL;
  }
  if (Mode == VectorArithMode::Rmw2Stream) {
    // CRITICAL: RMW dst MUST require strict Read|Write (3)! Rejects W-only perm=2!
    if (!CheckPage(DstVA, DstPage, DstPermsEp, 3ULL, SeqReadTag | 2ULL)) {
      return 0ULL;
    }
  } else {
    // srcB: independent Read (1)
    if (!CheckPage(SrcBVA, SrcBPage, SrcBPermsEp, 1ULL, SeqReadTag)) {
      return 0ULL;
    }
    // Pure-store dst: Write (2) only
    if (!CheckPage(DstVA, DstPage, DstPermsEp, 2ULL, SeqReadTag ^ 3ULL)) {
      return 0ULL;
    }
  }
  uint64_t MaxIters = std::min<uint64_t>({
    (kVecArithPageSize - (SrcAVA & kVecArithPageMask)) / StrideBytes,
    (kVecArithPageSize - (DstVA & kVecArithPageMask)) / StrideBytes,
    RemBytes / StrideBytes,
    BudgetInsns / InsnsPerIter,
  });
  if (Mode == VectorArithMode::PureStore3Stream) {
    MaxIters = std::min<uint64_t>(MaxIters, (kVecArithPageSize - (SrcBVA & kVecArithPageMask)) / StrideBytes);
  }
  if (MaxIters < 2ULL) {
    return 0ULL;
  }
  return MaxIters - 1ULL; // Always reserve >= 1 exact tail iteration
}

// Zero-check inner burst emitter with strict Phase 1 (loads) -> Phase 2 (ALU) -> Phase 3 (stores).
template <typename WasmBuilder>
void EmitVectorArithBurstLoop(
  WasmBuilder& F,
  const VectorArithBurstPlan& P,
  uint32_t HostSrcALocal,
  uint32_t HostSrcBLocal, // unused in Rmw2Stream
  uint32_t HostDstLocal,
  uint32_t RemItersLocal) {
  F.Loop();
  // Phase 1: ALL loads complete before ANY store (exact overlap/aliasing & XMM order).
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    const auto& L = P.Lanes[I];
    F.LocalGet(P.Mode == VectorArithMode::Rmw2Stream ? HostDstLocal : HostSrcALocal);
    (void)F.V128Load(L.Offset, 0U);
    F.LocalSet(L.Src1XmmLocal);
    F.LocalGet(P.Mode == VectorArithMode::Rmw2Stream ? HostSrcALocal : HostSrcBLocal);
    (void)F.V128Load(L.Offset, 0U);
    F.LocalSet(L.Src2XmmLocal);
  }
  // Phase 2: ALL elementwise integer/bitwise SIMD ALU ops.
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    const auto& L = P.Lanes[I];
    F.LocalGet(L.Src1XmmLocal);
    F.LocalGet(L.Src2XmmLocal);
    switch (L.Op) {
    case VectorArithOpKind::VAdd:
      switch (L.ElemBytes) {
      case 1: F.I8x16Add(); break;
      case 2: F.I16x8Add(); break;
      case 4: F.I32x4Add(); break;
      case 8: F.I64x2Add(); break;
      }
      break;
    case VectorArithOpKind::VSub:
      switch (L.ElemBytes) {
      case 1: F.I8x16Sub(); break;
      case 2: F.I16x8Sub(); break;
      case 4: F.I32x4Sub(); break;
      case 8: F.I64x2Sub(); break;
      }
      break;
    case VectorArithOpKind::VAnd:  F.V128And(); break;
    case VectorArithOpKind::VOr:   F.V128Or(); break;
    case VectorArithOpKind::VXor:  F.V128Xor(); break;
    case VectorArithOpKind::VAndN: F.V128AndNot(); break;
    case VectorArithOpKind::VOrN:  F.V128Not(); F.V128Or(); break;
    }
    F.LocalSet(L.OutXmmLocal);
  }
  // Phase 3: ALL stores commit sequentially.
  for (uint32_t I = 0; I < P.NumOps; ++I) {
    const auto& L = P.Lanes[I];
    F.LocalGet(HostDstLocal);
    F.LocalGet(L.OutXmmLocal);
    (void)F.V128Store(L.Offset, 0U);
  }
  F.LocalGet(HostSrcALocal);
  F.I64Const(static_cast<int64_t>(P.StrideBytes));
  F.I64Add();
  F.LocalSet(HostSrcALocal);
  if (P.Mode == VectorArithMode::PureStore3Stream) {
    F.LocalGet(HostSrcBLocal);
    F.I64Const(static_cast<int64_t>(P.StrideBytes));
    F.I64Add();
    F.LocalSet(HostSrcBLocal);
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
