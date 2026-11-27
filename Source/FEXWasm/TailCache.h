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
  std::array<WasmTailCacheEntry, WasmTailCacheSize> Entries {};

  static constexpr size_t Index(uint64_t GuestRIP) noexcept {
    return static_cast<size_t>((GuestRIP ^ (GuestRIP >> 12)) & (WasmTailCacheSize - 1));
  }

  void Sync(uint64_t Epoch) noexcept {
    if (LocalEpoch != Epoch) {
      Entries.fill({});
      LocalEpoch = Epoch;
    }
  }

  uint64_t Lookup(uint64_t GuestRIP, uint64_t CurrentEpoch) noexcept {
    if (LocalEpoch != CurrentEpoch) {
      Sync(CurrentEpoch);
      return 0;
    }
    const auto& Entry = Entries[Index(GuestRIP)];
    if (Entry.GuestRIP == GuestRIP && Entry.Slot != 0) {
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
      Entries[Index(GuestRIP)] = {GuestRIP, Slot};
    }
  }
};

} // namespace FEXCore::CPU
