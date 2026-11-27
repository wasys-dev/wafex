// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMemoryCache.h"

#include <cassert>
#include <cstdint>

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

  // Multi-thread (> 1) bypasses fast path without wiping valid single-thread entry.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load(), 2) == 0);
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

  return 0;
}
