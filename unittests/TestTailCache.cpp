// SPDX-License-Identifier: MIT
#include "FEXWasm/TailCache.h"

#include <cassert>
#include <cstdint>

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
  assert(Cache.Lookup(0x401000, E2) == 0);

  return 0;
}
