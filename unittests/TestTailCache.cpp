// SPDX-License-Identifier: MIT
#include "FEXWasm/TailCache.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>

int main() {
  using namespace FEXCore::CPU;

  GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);
  WasmTailCache Cache {};

  // Initial lookup misses and syncs LocalEpoch to 1.
  assert(Cache.Lookup(0x401000, GlobalWasmTailCacheEpoch.load()) == 0);
  assert(Cache.LocalEpoch == 1);

  // Insert with matching epochs populates the direct-mapped entry.
  const uint64_t E1 = GlobalWasmTailCacheEpoch.load();
  Cache.Insert(0x401000, 42, E1, E1);
  assert(Cache.Lookup(0x401000, E1) == 42);
  assert(Cache.Lookup(0x402000, E1) == 0);

  // Bumping the global epoch invalidates existing entries on next lookup.
  FEXWasmBumpTailCacheEpoch();
  const uint64_t E2 = GlobalWasmTailCacheEpoch.load();
  assert(E2 == 2);
  assert(Cache.Lookup(0x401000, E2) == 0);
  assert(Cache.LocalEpoch == 2);

  // TOCTOU guard: Insert with EpochBefore != EpochAfter must not cache stale slot.
  Cache.Insert(0x401000, 77, E1, E2);
  assert(Cache.Lookup(0x401000, E2) == 0);

  // Re-inserting under current epoch succeeds; colliding RIP replaces entry.
  Cache.Insert(0x401000, 88, E2, E2);
  assert(Cache.Lookup(0x401000, E2) == 88);
  const uint64_t CollidingRIP = 0x401000 ^ (1ULL << 22);
  static_assert(WasmTailCache::Index(0x401000) == WasmTailCache::Index(0x401000 ^ (1ULL << 22)));
  Cache.Insert(CollidingRIP, 99, E2, E2);
  assert(Cache.Lookup(CollidingRIP, E2) == 99);
  const uint64_t CollidingRIP2 = 0x401000 ^ (2ULL << 22);
  Cache.Insert(CollidingRIP2, 100, E2, E2);
  assert(Cache.Lookup(CollidingRIP2, E2) == 100);
  assert(Cache.Lookup(0x401000, E2) == 0);

  // 2-entry MRU last-hit fast-path + micro-benchmark.
  Cache.Insert(0x501000, 111, E2, E2);
  Cache.Insert(0x502000, 222, E2, E2);
  assert(Cache.Lookup(0x501000, E2) == 111);
  const uint64_t BeforeFastHits = Cache.FastHits;
  const auto T0 = std::chrono::steady_clock::now();
  uint64_t Sink = 0;
  for (uint32_t i = 0; i < 100000; ++i) {
    Sink += Cache.Lookup(0x501000, E2);
  }
  const auto T1 = std::chrono::steady_clock::now();
  assert(Sink == 100000ULL * 111ULL);
  assert(Cache.FastHits == BeforeFastHits + 100000);
  const double NsPerLookup =
      std::chrono::duration<double, std::nano>(T1 - T0).count() / 100000.0;
  std::printf("TestTailCache: MRU 100k lookups = %.2f ns/op\n", NsPerLookup);

  // Alternating 2-RIP lookups achieve >= 99% FastHits over 1000 lookups.
  const uint64_t AltBefore = Cache.FastHits;
  for (uint32_t i = 0; i < 1000; ++i) {
    const uint64_t rip = (i & 1u) ? 0x502000 : 0x501000;
    const uint64_t expected = (i & 1u) ? 222 : 111;
    assert(Cache.Lookup(rip, E2) == expected);
  }
  assert(Cache.FastHits - AltBefore >= 990);

  // Epoch bump invalidates both MRU fast-path entries as well.
  FEXWasmBumpTailCacheEpoch();
  const uint64_t E3 = GlobalWasmTailCacheEpoch.load();
  assert(Cache.Lookup(0x501000, E3) == 0);
  assert(Cache.LastEntry0.GuestRIP == 0);
  assert(Cache.LastEntry1.GuestRIP == 0);

  // 3-RIP working set after epoch bump: MRU holds 2 entries, table holds all 3, and Slot==0 is ignored.
  Cache.Insert(0x601000, 301, E3, E3);
  Cache.Insert(0x602000, 302, E3, E3);
  Cache.Insert(0x603000, 303, E3, E3);
  Cache.Insert(0x604000, 0, E3, E3);
  assert(Cache.Lookup(0x604000, E3) == 0);
  assert(Cache.Lookup(0x601000, E3) == 301);
  assert(Cache.Lookup(0x602000, E3) == 302);
  assert(Cache.Lookup(0x603000, E3) == 303);

  // Compat32-tagged keys (bit 63 set) stay isolated from 64-bit keys at identical low RIPs.
  const uint64_t Rip32Key = 0x00401000ULL | (1ULL << 63);
  const uint64_t Rip64Key = 0x00401000ULL;
  Cache.Insert(Rip32Key, 401, E3, E3);
  Cache.Insert(Rip64Key, 402, E3, E3);
  assert(Cache.Lookup(Rip32Key, E3) == 401);
  assert(Cache.Lookup(Rip64Key, E3) == 402);

  return 0;
}
