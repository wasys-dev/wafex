// SPDX-License-Identifier: MIT
#include "Interface/Core/TailCache.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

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
  WafexBumpTailCacheEpoch();
  const uint64_t E2 = GlobalWasmTailCacheEpoch.load();
  assert(E2 == 2);
  assert(Cache.Lookup(0x401000, E2) == 0);
  assert(Cache.LocalEpoch == 2);

  // TOCTOU guard: Insert with EpochBefore != EpochAfter must not cache stale slot.
  Cache.Insert(0x401000, 77, E1, E2);
  assert(Cache.Lookup(0x401000, E2) == 0);

  // Re-inserting under current epoch succeeds; colliding RIP replaces entry.
  static_assert(WasmTailCacheSize == 65536);
  Cache.Insert(0x401000, 88, E2, E2);
  assert(Cache.Lookup(0x401000, E2) == 88);
  constexpr uint64_t CollidingRIP = 0x40c520;
  constexpr uint64_t CollidingRIP2 = 0x413511;
  static_assert(WasmTailCache::Index(0x401000) == WasmTailCache::Index(CollidingRIP));
  static_assert(WasmTailCache::Index(0x401000) == WasmTailCache::Index(CollidingRIP2));
  Cache.Insert(CollidingRIP, 99, E2, E2);
  assert(Cache.Lookup(CollidingRIP, E2) == 99);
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
  WafexBumpTailCacheEpoch();
  const uint64_t E3 = GlobalWasmTailCacheEpoch.load();
  assert(Cache.Lookup(0x501000, E3) == 0);
  assert(Cache.LastEntry0.GuestRIP == 0);
  assert(Cache.LastEntry1.GuestRIP == 0);

  // Simulate an H3 code_gen bump. The same numeric table slot may be reused
  // only after the epoch makes every old cached edge unreachable; an install
  // racing the bump must not be retained.
  WasmTailCache GatedChainCache {};
  const uint64_t SlotGeneration1 = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  GatedChainCache.Insert(0x511000, 700, SlotGeneration1, SlotGeneration1);
  assert(GatedChainCache.Lookup(0x511000, SlotGeneration1) == 700);
  WafexBumpTailCacheEpoch();
  const uint64_t SlotGeneration2 = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  assert(GatedChainCache.Lookup(0x511000, SlotGeneration2) == 0);
  GatedChainCache.Insert(0x511000, 701, SlotGeneration1, SlotGeneration2);
  assert(GatedChainCache.Lookup(0x511000, SlotGeneration2) == 0);
  GatedChainCache.Insert(0x511000, 700, SlotGeneration2, SlotGeneration2);
  assert(GatedChainCache.Lookup(0x511000, SlotGeneration2) == 700);

  // Z1 slot retirement also bumps the global epoch before the slot can be
  // published again, even when code_gen itself did not change.
  WafexBumpTailCacheEpoch();
  const uint64_t SlotRetirementEpoch = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  assert(SlotRetirementEpoch > SlotGeneration2);
  assert(GatedChainCache.Lookup(0x511000, SlotRetirementEpoch) == 0);
  GatedChainCache.Insert(0x511000, 700, SlotRetirementEpoch, SlotRetirementEpoch);
  assert(GatedChainCache.Lookup(0x511000, SlotRetirementEpoch) == 700);

  // 3-RIP working set after epoch bump: MRU holds 2 entries, table holds all 3, and Slot==0 is ignored.
  Cache.Insert(0x601000, 301, E3, E3);
  Cache.Insert(0x602000, 302, E3, E3);
  Cache.Insert(0x603000, 303, E3, E3);
  Cache.Insert(0x604000, 0, E3, E3);
  assert(Cache.Lookup(0x604000, E3) == 0);
  assert(Cache.Lookup(0x601000, E3) == 301);
  assert(Cache.Lookup(0x602000, E3) == 302);
  assert(Cache.Lookup(0x603000, E3) == 303);

  // Compat32-tagged keys (bit 63 set) stay isolated from 64-bit keys at identical low RIPs
  // and do not collide in the direct-mapped hash index.
  const uint64_t Rip32Key = 0x00401000ULL | (1ULL << 63);
  const uint64_t Rip64Key = 0x00401000ULL;
  static_assert(WasmTailCache::Index(0x00401000ULL | (1ULL << 63)) != WasmTailCache::Index(0x00401000ULL));
  Cache.Insert(Rip32Key, 401, E3, E3);
  Cache.Insert(Rip64Key, 402, E3, E3);
  assert(Cache.Lookup(Rip32Key, E3) == 401);
  assert(Cache.Lookup(Rip64Key, E3) == 402);

  // O(1) epoch-tag invalidation and 32-bit epoch wraparound safety.
  {
    WasmTailCache WrapCache {};
    const uint64_t LowEpoch1 = 1ULL;
    const uint64_t HighWrapZero = 0x100000000ULL;
    const uint64_t HighWrapOne = 0x100000001ULL;
    WrapCache.Insert(0x701000, 501, LowEpoch1, LowEpoch1);
    assert(WrapCache.Lookup(0x701000, LowEpoch1) == 501);
    assert(WrapCache.Entries[WasmTailCache::Index(0x701000) * WasmTailCacheWays].Epoch == 1u);

    // Normal epoch bump invalidates in O(1) without clearing untouched slots.
    assert(WrapCache.Lookup(0x701000, 2ULL) == 0);
    assert(WrapCache.Entries[WasmTailCache::Index(0x701000) * WasmTailCacheWays].Epoch == 1u);

    // Crossing 32-bit epoch boundary clears the table so Epoch==1 cannot alias.
    WrapCache.Insert(0x701000, 502, 2ULL, 2ULL);
    assert(WrapCache.Lookup(0x701000, HighWrapZero) == 0);
    assert(WrapCache.Entries[WasmTailCache::Index(0x701000) * WasmTailCacheWays].Slot == 0);
    assert(WrapCache.Lookup(0x701000, HighWrapOne) == 0);
    WrapCache.Insert(0x701000, 503, HighWrapOne, HighWrapOne);
    assert(WrapCache.Lookup(0x701000, HighWrapOne) == 503);
  }

  // Source-invariant checks for Dispatcher, JIT, and IRCompiler guards.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    auto ReadFileStr = [](const std::string& Path) {
      std::FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };
    const std::string DispSrc = ReadFileStr(Root + "Source/Interface/Core/Dispatcher/Dispatcher.cpp");
    assert(DispSrc.find("if (!Thread || !Thread->CTX || !Thread->LookupCache || !ActiveTailDispatch.Manager)") != std::string::npos);
    assert(DispSrc.find("if (FailLen > 0 && static_cast<size_t>(FailLen) < sizeof(FailBuf))") != std::string::npos);

    const std::string JitSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/JIT.cpp");
    assert(JitSrc.find("if (IR == nullptr || ThreadState == nullptr || ThreadState->CTX == nullptr)") != std::string::npos);

    const std::string IrSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/IRCompiler.cpp");
    assert(IrSrc.find("Block->GuestEntryOffset <= std::numeric_limits<uint64_t>::max() - Entry") != std::string::npos);
  }

  static_assert(offsetof(WasmTailCache, Entries) % 64 == 0);
  GlobalWasmTailCacheEpoch.store(0xFFFFFFFFULL, std::memory_order_release);
  WafexBumpTailCacheEpoch();
  assert(GlobalWasmTailCacheEpoch.load(std::memory_order_acquire) == 0x100000001ULL);
  GlobalWasmTailCacheEpoch.store(1, std::memory_order_release);

  return 0;
}
