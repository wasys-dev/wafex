// SPDX-License-Identifier: MIT
// Z2 W352: Shared inline pure-store span probe matching ExternalGuestMemory.cpp:66
// (`WafexWrite` caches pure stores with Perms=2, Read bit 0 clear).
//
// Checks `(Perms & 2) == 2 && EntryEpoch == CurrentEpoch` via:
//   (entry.PermsEpoch & (0xffffffff00000000 | 2)) == (SeqReadTag ^ 3)
// Accepts Perms=2 (W-only) and Perms=3 (RW); rejects Perms=0 (evicted/SMC),
// Perms=1 (RO/RX/SMC), dirty-tracked pages, stale epochs, null PageCache,
// Addr < 4096, and cross-page spans. Sets OutLocal to HostPtr on hit or 0 on miss.
// Never weakens strict RW ProbeWriteSpan (which remains `(Perms & 3) == 3`).
#pragma once

#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

template <typename WasmBuilder>
void EmitInlinePureStoreSpanProbe(
  WasmBuilder& Fn,
  uint32_t AddrLocal,
  uint64_t MaxOffset,
  uint32_t OutLocal,
  uint32_t PageCacheLocal,
  uint32_t SeqReadTagLocal) {
  constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
  constexpr uint32_t Scale = 5;
  constexpr uint32_t Unit = 1u << Scale;
  constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
  constexpr uint32_t PermRead = 1u;
  constexpr uint32_t PermWrite = 2u;
  static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
  static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));

  // Double block ensures OutLocal is strictly 0 on any miss and HostPtr on hit,
  // with zero extra scratch locals (AddrLocal must differ from OutLocal).
  (void)Fn.Block(); // $done (depth 1)
  (void)Fn.Block(); // $miss (depth 0)

  Fn.LocalGet(PageCacheLocal);
  Fn.I64Eqz();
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
  Fn.I64Const(std::bit_cast<int64_t>(EpochMask | PermWrite));
  Fn.I64And();
  Fn.LocalGet(SeqReadTagLocal);
  Fn.I64Const(static_cast<int64_t>(PermRead ^ PermWrite));
  Fn.I64Xor();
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

// Pure C++ reference predicate for host unit tests (exact bit-for-bit match with
// EmitInlinePureStoreSpanProbe above).
[[nodiscard]] constexpr bool CheckPureStorePageCacheEntry(
  uint64_t Addr,
  uint64_t MaxOffset,
  uint64_t EntryGuestPage,
  uint64_t EntryPermsEpoch,
  uint64_t SeqReadTag,
  bool HasCache) noexcept {
  if (!HasCache) {
    return false;
  }
  constexpr uint64_t kEpochMask = UINT64_C(0xffffffff00000000);
  constexpr uint64_t kPermRead = 1ULL;
  constexpr uint64_t kPermWrite = 2ULL;
  if ((EntryPermsEpoch & (kEpochMask | kPermWrite)) != (SeqReadTag ^ (kPermRead ^ kPermWrite))) {
    return false;
  }
  if ((Addr - EntryGuestPage) > MaxOffset) {
    return false;
  }
  return true;
}

} // namespace FEXCore::CPU::Wasm64
