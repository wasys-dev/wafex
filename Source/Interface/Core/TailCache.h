// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace FEXCore::CPU {

inline constexpr size_t WasmTailCacheWays = 2;
inline constexpr size_t WasmTailCacheSets = 32768;
inline constexpr size_t WasmTailCacheSize = WasmTailCacheSets * WasmTailCacheWays;
inline constexpr uint64_t WasmTailCacheHashMul = 0x9E3779B97F4A7C15ULL;
inline constexpr uint32_t WasmTailCacheSetIndexBits = 15;
inline constexpr uint32_t WasmTailCacheSetByteShift = 5;
inline constexpr uint32_t WasmTailCacheHashShift = 64u - WasmTailCacheSetIndexBits;
inline constexpr uint32_t WasmTailCacheByteOffsetShift = WasmTailCacheHashShift - WasmTailCacheSetByteShift;
inline constexpr uint64_t WasmTailCacheSetByteMask =
  static_cast<uint64_t>(WasmTailCacheSets - 1) << WasmTailCacheSetByteShift;
static_assert((WasmTailCacheSets & (WasmTailCacheSets - 1)) == 0,
              "WasmTailCacheSets must be a power of two");
static_assert(WasmTailCacheSets == (1u << WasmTailCacheSetIndexBits),
              "WasmTailCacheSets must match WasmTailCacheSetIndexBits");
static_assert(WasmTailCacheWays == 2,
              "WasmTailCache inline probe is specialized for 2-way sets");
static_assert((WasmTailCacheSize & (WasmTailCacheSize - 1)) == 0,
              "WasmTailCacheSize must be a power of two");

struct WasmTailCacheEntry {
  uint64_t GuestRIP {};
  uint32_t Slot {};
  uint32_t Epoch {};
};
static_assert(sizeof(WasmTailCacheEntry) == 16, "WasmTailCacheEntry must be 16 bytes for shift-indexed inline probe");
static_assert((sizeof(WasmTailCacheEntry) * WasmTailCacheWays) == (1u << WasmTailCacheSetByteShift),
              "2-way WasmTailCache set must match WasmTailCacheSetByteShift (32 bytes)");
static_assert(offsetof(WasmTailCacheEntry, Slot) == 8 && offsetof(WasmTailCacheEntry, Epoch) == 12,
              "Slot and Epoch must be packed in the upper 64-bit word");

inline std::atomic<uint64_t> GlobalWasmTailCacheEpoch {1};

inline void WafexBumpTailCacheEpoch() noexcept {
  uint64_t Cur = GlobalWasmTailCacheEpoch.load(std::memory_order_relaxed);
  for (;;) {
    uint64_t Next = Cur + 1;
    if (__builtin_expect(static_cast<uint32_t>(Next) == 0, 0)) {
      ++Next;
    }
    if (GlobalWasmTailCacheEpoch.compare_exchange_weak(
          Cur, Next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
      return;
    }
  }
}

struct alignas(64) WasmTailCache {
  uint64_t LocalEpoch {};
  uint64_t FastHits {};
  WasmTailCacheEntry LastEntry0 {};
  WasmTailCacheEntry LastEntry1 {};
  alignas(64) std::array<WasmTailCacheEntry, WasmTailCacheSize> Entries {};

  // 2-way set-associative index in [0, WasmTailCacheSets) using Fibonacci hash
  // so all 64 key bits (including Compat32Tag bit 63) mix identically across
  // Pure64Bit, !Pure64Bit, TailCache.h, and SnapshotDispatch.c.
  static constexpr size_t Index(uint64_t GuestRIP) noexcept {
    return static_cast<size_t>((GuestRIP * WasmTailCacheHashMul) >> WasmTailCacheHashShift);
  }

  void Clear() noexcept {
    Entries.fill({});
    LastEntry0 = {};
    LastEntry1 = {};
    LocalEpoch = 0;
    FastHits = 0;
  }

  void Sync(uint64_t Epoch) noexcept {
    if (LocalEpoch != Epoch) {
      if ((Epoch >> 32) != (LocalEpoch >> 32) || static_cast<uint32_t>(Epoch) == 0) {
        Entries.fill({});
      }
      LastEntry0 = {};
      LastEntry1 = {};
      LocalEpoch = Epoch;
    }
  }

  uint64_t Lookup(uint64_t GuestRIP, uint64_t CurrentEpoch) noexcept {
    if (__builtin_expect(LocalEpoch != CurrentEpoch, 0)) {
      Sync(CurrentEpoch);
      return 0;
    }
    const uint32_t EntryEpoch = static_cast<uint32_t>(CurrentEpoch);
    auto PromoteToMainTable = [&](const WasmTailCacheEntry& Hit) noexcept {
      WasmTailCacheEntry* Set = &Entries[Index(GuestRIP) * WasmTailCacheWays];
      if (Set[0].GuestRIP == GuestRIP && Set[0].Epoch == EntryEpoch) {
        return;
      }
      if (Set[0].GuestRIP != GuestRIP && Set[0].Epoch == EntryEpoch) {
        Set[1] = Set[0];
      }
      Set[0] = Hit;
    };
    if (__builtin_expect(LastEntry0.GuestRIP == GuestRIP && LastEntry0.Slot != 0, 1)) {
      ++FastHits;
      PromoteToMainTable(LastEntry0);
      return LastEntry0.Slot;
    }
    if (LastEntry1.GuestRIP == GuestRIP && LastEntry1.Slot != 0) {
      ++FastHits;
      std::swap(LastEntry0, LastEntry1);
      PromoteToMainTable(LastEntry0);
      return LastEntry0.Slot;
    }
    if (EntryEpoch == 0) {
      return 0;
    }
    const WasmTailCacheEntry* Set = &Entries[Index(GuestRIP) * WasmTailCacheWays];
    for (size_t Way = 0; Way < WasmTailCacheWays; ++Way) {
      const auto& Entry = Set[Way];
      if (Entry.GuestRIP == GuestRIP) {
        if (Entry.Epoch == EntryEpoch && Entry.Slot != 0) {
          LastEntry1 = LastEntry0;
          LastEntry0 = Entry;
          return Entry.Slot;
        }
        return 0;
      }
    }
    return 0;
  }

  void Insert(uint64_t GuestRIP, uint64_t Slot, uint64_t EpochBefore, uint64_t EpochAfter) noexcept {
    if (EpochBefore != EpochAfter) {
      Sync(EpochAfter);
      return;
    }
    Sync(EpochAfter);
    const uint32_t EntryEpoch = static_cast<uint32_t>(EpochAfter);
    if (Slot != 0 && Slot <= UINT32_MAX && EntryEpoch != 0) {
      const WasmTailCacheEntry Entry {GuestRIP, static_cast<uint32_t>(Slot), EntryEpoch};
      WasmTailCacheEntry* Set = &Entries[Index(GuestRIP) * WasmTailCacheWays];
      if (Set[0].GuestRIP != GuestRIP && Set[0].Epoch == EntryEpoch) {
        Set[1] = Set[0];
      }
      Set[0] = Entry;
      if (LastEntry0.GuestRIP != GuestRIP) {
        LastEntry1 = LastEntry0;
      }
      LastEntry0 = Entry;
    }
  }
};
static_assert(offsetof(WasmTailCache, Entries) % 64 == 0,
              "WasmTailCache::Entries must be 64-byte aligned");

} // namespace FEXCore::CPU
