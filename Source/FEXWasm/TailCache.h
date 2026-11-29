// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU {

inline constexpr size_t WasmTailCacheSize = 1024;
static_assert((WasmTailCacheSize & (WasmTailCacheSize - 1)) == 0,
              "WasmTailCacheSize must be a power of two");

struct WasmTailCacheEntry {
  uint64_t GuestRIP {};
  uint64_t Slot {};
};

inline std::atomic<uint64_t> GlobalWasmTailCacheEpoch {1};

inline void FEXWasmBumpTailCacheEpoch() noexcept {
  GlobalWasmTailCacheEpoch.fetch_add(1, std::memory_order_acq_rel);
}

struct WasmTailCache {
  uint64_t LocalEpoch {};
  uint64_t FastHits {};
  WasmTailCacheEntry LastEntry {};
  std::array<WasmTailCacheEntry, WasmTailCacheSize> Entries {};

  static constexpr size_t Index(uint64_t GuestRIP) noexcept {
    return static_cast<size_t>((GuestRIP ^ (GuestRIP >> 12)) & (WasmTailCacheSize - 1));
  }

  void Sync(uint64_t Epoch) noexcept {
    if (LocalEpoch != Epoch) {
      Entries.fill({});
      LastEntry = {};
      LocalEpoch = Epoch;
    }
  }

  uint64_t Lookup(uint64_t GuestRIP, uint64_t CurrentEpoch) noexcept {
    if (__builtin_expect(LocalEpoch != CurrentEpoch, 0)) {
      Sync(CurrentEpoch);
      return 0;
    }
    if (__builtin_expect(LastEntry.GuestRIP == GuestRIP && LastEntry.Slot != 0, 1)) {
      ++FastHits;
      return LastEntry.Slot;
    }
    const auto& Entry = Entries[Index(GuestRIP)];
    if (Entry.GuestRIP == GuestRIP && Entry.Slot != 0) {
      LastEntry = Entry;
      return Entry.Slot;
    }
    return 0;
  }

  void Insert(uint64_t GuestRIP, uint64_t Slot, uint64_t EpochBefore, uint64_t EpochAfter) noexcept {
    if (EpochBefore != EpochAfter) {
      Sync(EpochAfter);
      return;
    }
    Sync(EpochAfter);
    if (Slot != 0) {
      const WasmTailCacheEntry Entry {GuestRIP, Slot};
      Entries[Index(GuestRIP)] = Entry;
      LastEntry = Entry;
    }
  }
};

} // namespace FEXCore::CPU
