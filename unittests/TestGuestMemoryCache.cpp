// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMemoryCache.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <thread>
#include <vector>

int main() {
  using namespace FEXCore::CPU;

  GlobalGuestMemoryEpoch.store(1, std::memory_order_release);
  GlobalWasmActiveThreadCount.store(1, std::memory_order_release);

  WasmMemoryPageCache Cache {};
  constexpr uint64_t Id1 = 101;
  constexpr uint64_t Id2 = 202;
  constexpr uint64_t GuestPage = 0x100000ULL;
  constexpr uint64_t HostPage = 0x200000ULL;

  // Initial lookup misses.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == 0);

  // Insert RO page and verify read hit vs write miss.
  Cache.Insert(GuestPage, HostPage, 1 /* Read */, Id1, GlobalGuestMemoryEpoch.load());
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == HostPage + 0x10);
  assert(Cache.Lookup(GuestPage + 0x10, 8, 2, Id1, GlobalGuestMemoryEpoch.load(), 1) == 0);

  // Cross-page access bypasses fast path.
  assert(Cache.Lookup(GuestPage + 0xFFD, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == 0);
  assert(Cache.Lookup(GuestPage + 0xFF8, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == HostPage + 0xFF8);

  // Multi-thread (> 1) now hits fast path as well.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 2) == HostPage + 0x10);
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == HostPage + 0x10);

  // Page 0 (0x0..0xfff) is always rejected.
  Cache.Insert(0x0, HostPage, 3, Id1, GlobalGuestMemoryEpoch.load());
  assert(Cache.Lookup(0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 1) == 0);

  // Fork child reset restores active thread count to 1.
  FEXWasmTrackActiveThread();
  assert(GlobalWasmActiveThreadCount.load() == 2);
  FEXWasmResetActiveThreadCountAfterFork();
  assert(GlobalWasmActiveThreadCount.load() == 1);

  // BoundAddressSpaceIdentity mismatch invalidates cache.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id2, GlobalGuestMemoryEpoch.load(), 1) == 0);
  assert(Cache.BoundIdentity == Id2);

  // Re-insert under Id2 with RW, then bump epoch -> invalidates.
  Cache.Insert(GuestPage, HostPage, 3 /* Read | Write */, Id2, GlobalGuestMemoryEpoch.load());
  assert(Cache.Lookup(GuestPage + 0x20, 16, 2, Id2, GlobalGuestMemoryEpoch.load(), 1) == HostPage + 0x20);
  FEXWasmBumpGuestMemoryEpoch();
  assert(Cache.Lookup(GuestPage + 0x20, 16, 2, Id2, GlobalGuestMemoryEpoch.load(), 1) == 0);

  // Verify 1024-entry cache size.
  static_assert(WasmMemoryPageCacheSize == 1024);

  // Multi-threaded concurrency stress test: 4 reader threads + 1 writer thread.
  GlobalWasmActiveThreadCount.store(5, std::memory_order_release);
  GlobalGuestMemoryEpoch.store(1, std::memory_order_release);
  std::atomic<uint64_t> TotalHits {0};
  std::atomic<uint64_t> StaleHits {0};
  std::atomic<bool> StopReaders {false};
  std::atomic<uint64_t> SharedBackingEpoch {1};

  std::vector<std::thread> Readers;
  for (int t = 0; t < 4; ++t) {
    Readers.emplace_back([&, t]() {
      WasmMemoryPageCache LocalCache {};
      const uint64_t MyPage = GuestPage + static_cast<uint64_t>(t) * WasmMemoryPageSize;
      for (int iter = 0; iter < 5000 && !StopReaders.load(std::memory_order_relaxed); ++iter) {
        WasmGuestMemoryReadGuard ReadGuard(true);
        const uint64_t Epoch = GlobalGuestMemoryEpoch.load(std::memory_order_acquire);
        const uint64_t ExpectedHost = HostPage + Epoch * WasmMemoryPageSize;
        uint64_t Hit = LocalCache.Lookup(MyPage + 0x40, 8, 1, Id1, Epoch, 5);
        if (Hit != 0) {
          TotalHits.fetch_add(1, std::memory_order_relaxed);
          if (Hit != ExpectedHost + 0x40 || Epoch != SharedBackingEpoch.load(std::memory_order_acquire)) {
            StaleHits.fetch_add(1, std::memory_order_relaxed);
          }
        } else {
          LocalCache.Insert(MyPage, ExpectedHost, 1, Id1, Epoch);
        }
      }
    });
  }

  std::thread Writer([&]() {
    for (int i = 0; i < 200; ++i) {
      GlobalGuestMemoryRWLock.LockWrite();
      FEXWasmBumpGuestMemoryEpoch();
      SharedBackingEpoch.store(GlobalGuestMemoryEpoch.load(std::memory_order_relaxed),
                               std::memory_order_release);
      GlobalGuestMemoryRWLock.UnlockWrite();
      std::this_thread::yield();
    }
  });

  Writer.join();
  for (auto& r : Readers) {
    r.join();
  }
  assert(TotalHits.load() > 0);
  assert(StaleHits.load() == 0);
  assert(GlobalGuestMemoryRWLock.State.load() == 0);

  return 0;
}
