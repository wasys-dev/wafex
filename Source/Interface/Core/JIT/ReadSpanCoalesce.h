// SPDX-License-Identifier: MIT
// Z2 W379: Post-Build-2 sequential read-span coalescing helper for real libz loops
// (`adler32_do16_0x3200` interleaved non-aliasing rsp spills & `crc32_slice1_0x3830`
// alternating `[rdx+0..7]` byte loads + `[r13+idx*4]` dependent table loads).
//
// Strict safety invariants:
//   - Checks `(EntryPerms & 1) == 1 && EntryEpoch == CurrentEpoch` ONLY (strictly
//     rejects W-only Perms=2, evicted/SMC Perms=0, stale epoch, null cache, cross-page).
//   - Never weakens strict RW ProbeWriteSpan ((Perms & 3) == 3) or touches GuestIRCompiler.cpp.
//   - Never writes WasmMruWrite* or VerifiedSpanHasWrite; callers that mutate an MRU delta
//     local MUST call InvalidateVerifiedSpansForDelta().
//   - On miss or 4 KiB page crossing, falls back cleanly with zero side effects so exact
//     per-byte `#PF` faulting address and program order are preserved.
#pragma once

#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {

enum class SeqReadOpKind : uint8_t {
  BaseRead,      // Read from BaseLocal + Disp (Width bytes)
  BaseAddImm,    // Constant update: BaseLocal += Imm (tracked via BaseDelta)
  OtherRead,     // Dependent read-only load (e.g. crc32 table [r13+idx*4])
  RspSpill,      // Fixed-offset rsp-relative store/load spill (only when Base != rsp)
  AliasOrHazard, // Store to unknown base, non-const write to Base, call, branch, atomic
};

struct SeqReadOp {
  SeqReadOpKind Kind {SeqReadOpKind::AliasOrHazard};
  uint32_t BaseLocal {UINT32_MAX};
  int32_t Disp {0};
  uint32_t Width {1};
  int32_t Imm {0};
};

struct SeqReadSpanPlan {
  bool Valid {false};
  uint32_t BaseLocal {UINT32_MAX};
  int32_t MinOff {0};       // relative to entry BaseLocal value
  int32_t MaxEnd {0};       // exclusive end, relative to entry BaseLocal value
  uint32_t BaseReadCount {0};
  uint32_t SavedProbes {0};
  bool HasRspSpills {false};
  bool HasInterleavedReads {false};
  bool StoppedAtHazard {false};

  [[nodiscard]] constexpr uint32_t SpanBytes() const noexcept {
    return Valid && MaxEnd > MinOff ? static_cast<uint32_t>(MaxEnd - MinOff) : 0u;
  }
  [[nodiscard]] constexpr uint32_t MaxPageOffset() const noexcept {
    const uint32_t B = SpanBytes();
    return (B > 0u && B <= WasmMemoryPageSize) ? (WasmMemoryPageSize - B) : 0u;
  }
};

// Pure C++ reference planner matching adler32_do16_0x3200 and crc32_slice1_0x3830.
// Strictly stops on any AliasOrHazard (unknown store, call, branch, atomic, non-const Base write),
// or any BaseAddImm when AllowBaseAdvance is false, or any span > MaxSpanBytes (<= 64).
[[nodiscard]] inline SeqReadSpanPlan PlanSeqReadSpan(
  uint32_t TargetBaseLocal,
  uint32_t RspLocal,
  const SeqReadOp* Ops,
  size_t OpCount,
  bool AllowBaseAdvance = true,
  bool AllowRspSpills = true,
  uint32_t MaxSpanBytes = 64u) noexcept {
  SeqReadSpanPlan Plan {};
  if (TargetBaseLocal == UINT32_MAX || Ops == nullptr || OpCount == 0 || MaxSpanBytes == 0) {
    return Plan;
  }
  const uint32_t Cap = std::min<uint32_t>(MaxSpanBytes, WasmMemoryPageSize);
  int64_t BaseDelta = 0;
  int64_t MinOff = 0;
  int64_t MaxEnd = 0;
  bool HaveAny = false;

  for (size_t I = 0; I < OpCount; ++I) {
    const auto& Op = Ops[I];
    switch (Op.Kind) {
    case SeqReadOpKind::BaseRead: {
      if (Op.BaseLocal != TargetBaseLocal) {
        Plan.HasInterleavedReads = true;
        continue;
      }
      if (Op.Width == 0 || Op.Width > 16) {
        Plan.StoppedAtHazard = true;
        break;
      }
      const int64_t EffStart = BaseDelta + static_cast<int64_t>(Op.Disp);
      const int64_t EffEnd = EffStart + static_cast<int64_t>(Op.Width);
      if (HaveAny) {
        const int64_t NewMin = std::min(MinOff, EffStart);
        const int64_t NewMax = std::max(MaxEnd, EffEnd);
        if ((NewMax - NewMin) > static_cast<int64_t>(Cap)) {
          Plan.StoppedAtHazard = true;
          I = OpCount; // stop scanning cleanly
          break;
        }
        MinOff = NewMin;
        MaxEnd = NewMax;
      } else {
        MinOff = EffStart;
        MaxEnd = EffEnd;
        HaveAny = true;
      }
      ++Plan.BaseReadCount;
      continue;
    }
    case SeqReadOpKind::BaseAddImm: {
      if (Op.BaseLocal == TargetBaseLocal) {
        if (!AllowBaseAdvance) {
          Plan.StoppedAtHazard = true;
          I = OpCount;
          break;
        }
        BaseDelta += static_cast<int64_t>(Op.Imm);
        if (BaseDelta < -256 || BaseDelta > 256) {
          Plan.StoppedAtHazard = true;
          I = OpCount;
          break;
        }
      }
      continue;
    }
    case SeqReadOpKind::OtherRead: {
      Plan.HasInterleavedReads = true;
      continue;
    }
    case SeqReadOpKind::RspSpill: {
      // Never skip rsp spills when coalescing rsp itself or when disabled.
      if (!AllowRspSpills || TargetBaseLocal == RspLocal) {
        Plan.StoppedAtHazard = true;
        I = OpCount;
        break;
      }
      Plan.HasRspSpills = true;
      continue;
    }
    case SeqReadOpKind::AliasOrHazard: {
      Plan.StoppedAtHazard = true;
      I = OpCount;
      break;
    }
    }
  }

  if (HaveAny && Plan.BaseReadCount >= 2u && (MaxEnd - MinOff) > 0) {
    if (MinOff < std::numeric_limits<int32_t>::min() || MaxEnd > std::numeric_limits<int32_t>::max()) {
      Plan.StoppedAtHazard = true;
      return Plan;
    }
    Plan.Valid = true;
    Plan.BaseLocal = TargetBaseLocal;
    Plan.MinOff = static_cast<int32_t>(MinOff);
    Plan.MaxEnd = static_cast<int32_t>(MaxEnd);
    Plan.SavedProbes = Plan.BaseReadCount - 1u;
  }
  return Plan;
}

// Strict read-only PageCache predicate: accepts Perms=1 (RO) and Perms=3 (RW);
// strictly REJECTS Perms=2 (W-only!), Perms=0 (evicted/SMC), stale epoch, null cache,
// and any cross-page span.
[[nodiscard]] constexpr bool CheckReadOnlyPageCacheEntry(
  uint64_t Addr,
  uint64_t SpanBytes,
  uint64_t EntryGuestPage,
  uint64_t EntryPermsEpoch,
  uint64_t SeqReadTag,
  bool HasCache) noexcept {
  if (!HasCache || SpanBytes == 0 || SpanBytes > WasmMemoryPageSize ||
      Addr < WasmMemoryPageSize || (EntryGuestPage & WasmMemoryPageMask) != 0) {
    return false;
  }
  constexpr uint64_t kEpochMask = UINT64_C(0xffffffff00000000);
  constexpr uint64_t kPermRead = 1ULL;
  if ((EntryPermsEpoch & (kEpochMask | kPermRead)) != SeqReadTag) {
    return false;
  }
  if ((Addr - EntryGuestPage) > (WasmMemoryPageSize - SpanBytes)) {
    return false;
  }
  return true;
}

// Exact inline read-only span probe emitter matching CheckReadOnlyPageCacheEntry.
// On hit: OutLocal = HostPtr (Addr + HostDelta). On miss: OutLocal = 0 (zero side effects).
// Never modifies WasmMruWrite* or VerifiedSpan*; AddrLocal must differ from OutLocal.
template <typename WasmBuilder>
void EmitInlineSeqReadSpanProbe(
  WasmBuilder& Fn,
  uint32_t AddrLocal,
  uint64_t SpanBytes,
  uint32_t OutLocal,
  uint32_t PageCacheLocal,
  uint32_t SeqReadTagLocal) {
  constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
  constexpr uint32_t Scale = 5;
  constexpr uint32_t Unit = 1u << Scale;
  constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
  constexpr uint32_t PermRead = 1u;
  static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
  static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
  if (SpanBytes == 0 || SpanBytes > WasmMemoryPageSize) {
    Fn.I64Const(0);
    Fn.LocalSet(OutLocal);
    return;
  }
  const uint64_t MaxOffset = WasmMemoryPageSize - SpanBytes;

  (void)Fn.Block(); // $done
  (void)Fn.Block(); // $miss

  Fn.LocalGet(PageCacheLocal);
  Fn.I64Eqz();
  (void)Fn.BrIfUnlikely(0);

  Fn.LocalGet(AddrLocal);
  Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Fn.I64LtU();
  (void)Fn.BrIfUnlikely(0);

  Fn.LocalGet(AddrLocal);
  Fn.I64Const(WasmMemoryPageShift - Scale);
  Fn.I64ShrU();
  Fn.LocalGet(AddrLocal);
  Fn.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
  Fn.I64ShrU();
  Fn.I64Xor();
  Fn.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
  Fn.I64And();
  Fn.LocalGet(PageCacheLocal);
  Fn.I64Add();
  Fn.LocalTee(OutLocal);
  (void)Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms));
  Fn.I64Const(std::bit_cast<int64_t>(EpochMask | PermRead));
  Fn.I64And();
  Fn.LocalGet(SeqReadTagLocal);
  Fn.I64Ne();
  (void)Fn.BrIfUnlikely(0);

  Fn.LocalGet(AddrLocal);
  Fn.LocalGet(OutLocal);
  (void)Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage));
  Fn.I64Sub();
  Fn.I64Const(static_cast<int64_t>(MaxOffset));
  Fn.I64GtU();
  (void)Fn.BrIfUnlikely(0);

  Fn.LocalGet(AddrLocal);
  Fn.LocalGet(OutLocal);
  (void)Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta));
  Fn.I64Add();
  Fn.LocalSet(OutLocal);
  (void)Fn.Br(1);

  Fn.End(); // $miss
  Fn.I64Const(0);
  Fn.LocalSet(OutLocal);
  Fn.End(); // $done
}

// Compute exact byte-by-byte fallback read behavior for a page-crossing span:
// returns the first faulting byte offset in [0, SpanBytes), or SpanBytes if all bytes readable.
[[nodiscard]] constexpr size_t ExactReadSpanFallbackFaultOffset(
  uint64_t StartVA,
  size_t SpanBytes,
  uint64_t Page0VA,
  uint64_t Page0PermsEp,
  uint64_t Page1VA,
  uint64_t Page1PermsEp,
  uint64_t SeqReadTag) noexcept {
  for (size_t I = 0; I < SpanBytes; ++I) {
    if (I > std::numeric_limits<uint64_t>::max() - StartVA) {
      return I;
    }
    const uint64_t VA = StartVA + I;
    const uint64_t Pg = VA & ~WasmMemoryPageMask;
    const bool Ok0 = (Pg == Page0VA) && CheckReadOnlyPageCacheEntry(VA, 1u, Page0VA, Page0PermsEp, SeqReadTag, true);
    const bool Ok1 = (Pg == Page1VA) && CheckReadOnlyPageCacheEntry(VA, 1u, Page1VA, Page1PermsEp, SeqReadTag, true);
    if (!Ok0 && !Ok1) {
      return I;
    }
  }
  return SpanBytes;
}

} // namespace FEXCore::CPU::Wasm64
