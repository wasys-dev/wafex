// SPDX-License-Identifier: MIT
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/FrameProfile.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

int main() {
  using namespace FEXCore::CPU;

  // Memory-helper path counts partition entries and retain real sample denominators.
  {
    WasmThreadFrameProfile Profile {};
    for (uint64_t Index = 0; Index < WafexMemoryHelperSampleEvery - 1; ++Index) {
      const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarLoad);
      assert(!Sample.Sampled);
      WafexBeginMemoryHelperSlowPath(Sample);
      WafexFinishMemoryHelperSlowPath(Sample);
    }

    const auto FastSample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarLoad);
    assert(FastSample.Sampled);
    WafexRecordMemoryHelperFastReturn(FastSample);

    for (uint64_t Index = 0; Index < WafexMemoryHelperSampleEvery - 1; ++Index) {
      const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarLoad);
      assert(!Sample.Sampled);
      WafexBeginMemoryHelperSlowPath(Sample);
      WafexFinishMemoryHelperSlowPath(Sample);
    }

    const auto SlowSample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarLoad);
    assert(SlowSample.Sampled);
    WafexBeginMemoryHelperSlowPath(SlowSample);
    WafexFinishMemoryHelperSlowPath(SlowSample);

    const auto& ScalarLoad = Profile.MemoryHelpers[static_cast<std::size_t>(WasmMemoryHelperKind::ScalarLoad)];
    assert(ScalarLoad.EntryCount == 2 * WafexMemoryHelperSampleEvery);
    assert(ScalarLoad.FastReturnCount == 1);
    assert(ScalarLoad.SlowPathCount == ScalarLoad.EntryCount - ScalarLoad.FastReturnCount);
    assert(ScalarLoad.FastPathSampleCount == 1);
    assert(ScalarLoad.SlowPathSampleCount == 1);

    // Sampling uses an independent cursor for each operation kind.
    const auto VectorSample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::VectorLoad);
    assert(!VectorSample.Sampled);
  }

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
  WafexTrackActiveThread();
  assert(GlobalWasmActiveThreadCount.load() == 2);
  WafexResetActiveThreadCountAfterFork();
  assert(GlobalWasmActiveThreadCount.load() == 1);

  // BoundAddressSpaceIdentity mismatch invalidates cache.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id2, GlobalGuestMemoryEpoch.load(), 1) == 0);
  assert(Cache.BoundIdentity == Id2);

  // Re-insert under Id2 with RW, then bump epoch -> invalidates.
  Cache.Insert(GuestPage, HostPage, 3 /* Read | Write */, Id2, GlobalGuestMemoryEpoch.load());
  assert(Cache.Lookup(GuestPage + 0x20, 16, 2, Id2, GlobalGuestMemoryEpoch.load(), 1) == HostPage + 0x20);
  WafexBumpGuestMemoryEpoch();
  assert(Cache.Lookup(GuestPage + 0x20, 16, 2, Id2, GlobalGuestMemoryEpoch.load(), 1) == 0);

  // Verify 16384-entry cache size.
  static_assert(WasmMemoryPageCacheSize == 16384);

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
      WafexBumpGuestMemoryEpoch();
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
  assert(GlobalGuestMemoryRWLock.IsIdle());

  // 3-entry micro-TLB: alternating 3 hot pages should hit in micro-TLB without falling back to Entries.
  Cache.Clear();
  const uint64_t P1 = 0x50000;
  const uint64_t P2 = 0x60000;
  const uint64_t P3 = 0x70000;
  Cache.Insert(P1, 0xA0000, 1, Id1, 1);
  Cache.Insert(P2, 0xB0000, 1, Id1, 1);
  Cache.Insert(P3, 0xC0000, 1, Id1, 1);
  const uint64_t Before3WayHits = Cache.MicroTlbHits;
  assert(Cache.Lookup(P1 + 0x10, 4, 1, Id1, 1) == 0xA0010);
  assert(Cache.Lookup(P2 + 0x20, 4, 1, Id1, 1) == 0xB0020);
  assert(Cache.Lookup(P3 + 0x30, 4, 1, Id1, 1) == 0xC0030);
  assert(Cache.MicroTlbHits == Before3WayHits + 3);

  // Striped RWSpinLock stress test: 4 concurrent readers + 2 concurrent writers.
  {
    std::atomic<bool> StopStress {false};
    std::atomic<uint64_t> SharedSeq {0};
    std::atomic<uint64_t> Violations {0};
    std::vector<std::thread> StressThreads;
    for (int t = 0; t < 4; ++t) {
      StressThreads.emplace_back([&]() {
        while (!StopStress.load(std::memory_order_relaxed)) {
          WasmGuestMemoryReadGuard Guard(true);
          const uint64_t V1 = SharedSeq.load(std::memory_order_relaxed);
          if ((V1 & 1ULL) != 0) {
            Violations.fetch_add(1, std::memory_order_relaxed);
          }
          const uint64_t V2 = SharedSeq.load(std::memory_order_relaxed);
          if (V1 != V2) {
            Violations.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }
    for (int w = 0; w < 2; ++w) {
      StressThreads.emplace_back([&]() {
        for (int iter = 0; iter < 500; ++iter) {
          GlobalGuestMemoryRWLock.LockWrite();
          SharedSeq.fetch_add(1, std::memory_order_relaxed);
          SharedSeq.fetch_add(1, std::memory_order_relaxed);
          GlobalGuestMemoryRWLock.UnlockWrite();
        }
      });
    }
    // Wait for writers (last 2 threads), then stop readers.
    StressThreads[4].join();
    StressThreads[5].join();
    StopStress.store(true, std::memory_order_release);
    for (int t = 0; t < 4; ++t) {
      StressThreads[t].join();
    }
    assert(Violations.load() == 0);
    assert(GlobalGuestMemoryRWLock.IsIdle());
  }

  // Micro-TLB hit verification and micro-benchmark for repeated same-page & alternating 2-page accesses.
  Cache.Clear();
  const uint64_t BenchEpoch = GlobalGuestMemoryEpoch.load(std::memory_order_acquire);
  const uint64_t GuestPage2 = GuestPage + WasmMemoryPageSize;
  const uint64_t HostPage2 = HostPage + WasmMemoryPageSize;
  Cache.Insert(GuestPage, HostPage, 3, Id1, BenchEpoch);
  Cache.Insert(GuestPage2, HostPage2, 3, Id1, BenchEpoch);
  // Both GuestPage and GuestPage2 are in the 2-entry MRU micro-TLB (LastEntry0=GuestPage2, LastEntry1=GuestPage).
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, BenchEpoch) == HostPage + 0x10);
  const uint64_t BeforeHits = Cache.MicroTlbHits;
  const auto T0 = std::chrono::steady_clock::now();
  uint64_t Sink = 0;
  for (uint32_t i = 0; i < 100000; ++i) {
    Sink += Cache.Lookup(GuestPage + (i & 0xFF8u), 8, 1, Id1, BenchEpoch);
  }
  const auto T1 = std::chrono::steady_clock::now();
  assert(Sink != 0);
  assert(Cache.MicroTlbHits == BeforeHits + 100000);
  const double NsPerLookup =
      std::chrono::duration<double, std::nano>(T1 - T0).count() / 100000.0;
  std::printf("TestGuestMemoryCache: micro-TLB 100k same-page lookups = %.2f ns/op\n", NsPerLookup);

  // Alternating 2-page access (e.g. stack + heap / memcpy src + dst) over 1000 lookups >= 99% hits.
  const uint64_t AltBefore = Cache.MicroTlbHits;
  for (uint32_t i = 0; i < 1000; ++i) {
    const uint64_t gp = (i & 1u) ? GuestPage2 : GuestPage;
    const uint64_t hp = (i & 1u) ? HostPage2 : HostPage;
    assert(Cache.Lookup(gp + 0x20, 8, 1, Id1, BenchEpoch) == hp + 0x20);
  }
  const uint64_t AltHits = Cache.MicroTlbHits - AltBefore;
  assert(AltHits >= 990);

  // Epoch bump invalidates both micro-TLB entries as well as L1.
  WafexBumpGuestMemoryEpoch();
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, GlobalGuestMemoryEpoch.load()) == 0);
  assert(Cache.LastEntry0.GuestPage == 0);
  assert(Cache.LastEntry1.GuestPage == 0);

  // Fast-fail zero-width, zero-identity, oversized-width, and unaligned Insert guards.
  const uint64_t EpochNow = GlobalGuestMemoryEpoch.load();
  Cache.Insert(GuestPage, HostPage, 3, Id1, EpochNow);
  assert(Cache.Lookup(GuestPage + 0x10, 0, 1, Id1, EpochNow) == 0);
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, 0, EpochNow) == 0);
  assert(Cache.Lookup(GuestPage, static_cast<uint32_t>(WasmMemoryPageSize + 1), 1, Id1, EpochNow) == 0);
  const uint64_t GuestPage3 = GuestPage + 2 * WasmMemoryPageSize;
  Cache.Insert(GuestPage3 + 1, HostPage, 3, Id1, EpochNow);
  assert(Cache.Lookup(GuestPage3 + 0x10, 8, 1, Id1, EpochNow) == 0);

  // Cross-page access and mismatched AddressSpaceIdentity miss cleanly.
  assert(Cache.Lookup(GuestPage + WasmMemoryPageSize - 4, 8, 1, Id1, EpochNow) == 0);
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1 + 1, EpochNow) == 0);

  // O(1) epoch-tagged Sync(): normal epoch bump invalidates without zeroing Entries,
  // while 32-bit epoch wrap performs a full clear so low-32-bit tags cannot collide.
  static_assert(sizeof(WasmMemoryPageCacheEntry) == 32);
  Cache.Clear();
  const uint64_t TagEpoch1 = 1;
  const uint64_t TagEpoch2 = 2;
  const size_t Slot = WasmMemoryPageCache::Index(GuestPage);
  Cache.Insert(GuestPage, HostPage, 3, Id1, TagEpoch1);
  assert(Cache.Entries[Slot].EntryEpoch == 1u);
  assert(Cache.Entries[Slot].HostDelta == HostPage - GuestPage);
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, TagEpoch1) == HostPage + 0x10);
  // Bump epoch within same 32-bit window: misses, and Entries[Slot] was not zeroed.
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, TagEpoch2) == 0);
  assert(Cache.Entries[Slot].EntryEpoch == 1u);
  assert(Cache.Entries[Slot].GuestPage == GuestPage);
  // 32-bit epoch wrap (high 32 bits change) performs full clear so old EntryEpoch == 1 cannot collide.
  const uint64_t WrappedEpoch = (1ULL << 32) | 1ULL;
  assert(Cache.Lookup(GuestPage + 0x10, 8, 1, Id1, WrappedEpoch) == 0);
  assert(Cache.Entries[Slot].EntryEpoch == 0u);
  assert(Cache.Entries[Slot].GuestPage == 0u);

  // LinuxModuleTransport, CallbackRegistry, and CallbackTrampoline retain bounds and leak-safety guards.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string TransportSrc = ReadFileStr(Root + "Source/Interface/Utils/LinuxModuleTransport.cpp");
    assert(TransportSrc.find("Shift < 35") != std::string::npos);
    assert(TransportSrc.find("Shift < 64") != std::string::npos);
    assert(TransportSrc.find("dlclose(Handle)") != std::string::npos);
    assert(TransportSrc.find("HasExpectedBlockExports") != std::string::npos);

    const std::string RegistrySrc = ReadFileStr(Root + "Source/Interface/Thunk/CallbackRegistry.cpp");
    assert(RegistrySrc.find("MaxCallbackParameters = 256") != std::string::npos);
    assert(RegistrySrc.find("SlotConflicts(") != std::string::npos);
    assert(RegistrySrc.find("Record->Info.CallCallback = nullptr") != std::string::npos);

    const std::string TrampolineSrc = ReadFileStr(Root + "Source/Interface/Thunk/CallbackTrampoline.cpp");
    assert(TrampolineSrc.find("MaxCallbackParameters = 256") != std::string::npos);
    assert(TrampolineSrc.find("MaxMemory64Pages = uint64_t{1} << 48") != std::string::npos);

    const std::string MapAnonSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SoftwareMapAnonymous.cpp");
    assert(MapAnonSrc.find("const bool NeedsGuestPlacement = !Fixed && !NoReplace;") != std::string::npos);
    assert(MapAnonSrc.find("DefaultAnonymousPlacementLimit = (1ULL << 47) - GuestPageSize;") != std::string::npos);
    assert(MapAnonSrc.find("ErrorResult(errno != 0 ? errno : ENOMEM)") != std::string::npos);

    const std::string CodeMgrSrc = ReadFileStr(Root + "Source/Interface/Core/CodeManager.cpp");
    assert(CodeMgrSrc.find("if (Module == nullptr || Field == nullptr)") != std::string::npos);
    assert(CodeMgrSrc.find("if (Body.Data == nullptr || Body.Size == 0)") != std::string::npos);
    assert(CodeMgrSrc.find("Previous->Last != UINT64_MAX && Previous->Last + 1 == HandleId") != std::string::npos);

    const std::string CodeInvSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/CodeInvalidation.cpp");
    assert(CodeInvSrc.find("Frame == nullptr") != std::string::npos);
    assert(CodeInvSrc.find("Thread == nullptr") != std::string::npos);
    assert(CodeInvSrc.find("Thread->CTX == nullptr") != std::string::npos);
    assert(CodeInvSrc.find("WafexBumpTailCacheEpoch()") != std::string::npos);

    const std::string CodeValSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/CodeValidation.cpp");
    assert(CodeValSrc.find("Length == 0 || Length > MaximumCodeValidationLength") != std::string::npos);
    assert(CodeValSrc.find("std::numeric_limits<std::uint64_t>::max() - Address") != std::string::npos);
    assert(CodeValSrc.find("RecordInstructionFetchFault(Frame, FaultAddress)") != std::string::npos);

    const std::string MapFileSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SoftwareMapFile.cpp");
    assert(MapFileSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(MapFileSrc.find("static_cast<std::uint64_t>(Offset) > std::numeric_limits<std::uint64_t>::max() - RoundedLength") !=
           std::string::npos);

    const std::string MapRemapSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SoftwareMapRemap.cpp");
    assert(MapRemapSrc.find("RoundGuestLength") != std::string::npos);
    assert(MapRemapSrc.find("RangeEnd") != std::string::npos);

    const std::string SharedAnonSrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp");
    assert(SharedAnonSrc.find("ObjectSize > std::numeric_limits<std::uint64_t>::max() - ObjectHostBase") != std::string::npos);
  }

  // Tracked dirty-page bitset and WasmMemoryPageCache write-permission masking.
  {
    assert(ActiveTrackedDirtyRangeCount.load() == 0);
    constexpr uint64_t TrackBase = 0x400000ULL;
    constexpr uint64_t TrackSize = 4 * WasmMemoryPageSize;
    const uint64_t EpochBefore = GlobalGuestMemoryEpoch.load();
    const uint64_t SeqBeforeTrack = GlobalGuestMemorySeq.load();

    TrackGuestDirtyRange(TrackBase, TrackSize);
    assert(ActiveTrackedDirtyRangeCount.load() == 1);
    assert(GlobalGuestMemoryEpoch.load() == EpochBefore);
    assert(GlobalGuestMemorySeq.load() == SeqBeforeTrack + 2);

    // Initially all tracked pages are dirty (1) so first submit uploads everything.
    std::vector<uint8_t> DirtySnapshot;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(TrackBase, TrackSize, DirtySnapshot, AnyDirty));
    assert(AnyDirty);
    assert(DirtySnapshot.size() == 4);
    for (uint8_t V : DirtySnapshot) {
      assert(V == 1);
    }

    // After clearing, all pages are clean (0).
    assert(IsTrackedGuestPageClean(TrackBase));
    assert(IsTrackedGuestPageClean(TrackBase + WasmMemoryPageSize));
    assert(SnapshotAndClearTrackedDirtyRange(TrackBase, TrackSize, DirtySnapshot, AnyDirty));
    assert(!AnyDirty);

    // Read-path Insert on a clean tracked page masks off Write (2), leaving Read (1).
    Cache.Clear();
    const uint64_t CurEpoch = GlobalGuestMemoryEpoch.load();
    Cache.Insert(TrackBase, 0x800000ULL, 3 /* Read | Write */, Id1, CurEpoch, 1 /* Read */);
    assert(Cache.Lookup(TrackBase + 0x10, 4, 1 /* Read */, Id1, CurEpoch) == 0x800010ULL);
    assert(Cache.Lookup(TrackBase + 0x10, 4, 2 /* Write */, Id1, CurEpoch) == 0);

    // WasmMemoryPageCache keeps Write masked on tracked pages (so SnapshotAndClear
    // never needs to bump GlobalGuestMemorySeq), while FlatWritePages caches dirty writes
    // and revokes only the cleared pages in SnapshotAndClearTrackedDirtyRange.
    MarkGuestDirtyRange(TrackBase + WasmMemoryPageSize + 0x20, 4);
    assert(IsTrackedGuestPageClean(TrackBase));
    assert(!IsTrackedGuestPageClean(TrackBase + WasmMemoryPageSize));
    Cache.Insert(TrackBase + WasmMemoryPageSize, 0x801000ULL, 3 /* Read | Write */, Id1, CurEpoch, 2 /* Write */);
    assert(Cache.Lookup(TrackBase + WasmMemoryPageSize + 0x20, 4, 1 /* Read */, Id1, CurEpoch) == 0x801020ULL);
    assert(Cache.Lookup(TrackBase + WasmMemoryPageSize + 0x20, 4, 2 /* Write */, Id1, CurEpoch) == 0);

    std::array<std::atomic<uint64_t>, 2048> MockFlatWP {};
    const size_t DirtyIdx = (TrackBase + WasmMemoryPageSize) >> WasmMemoryPageShift;
    const size_t CleanIdx = TrackBase >> WasmMemoryPageShift;
    MockFlatWP[DirtyIdx].store(0x801000ULL, std::memory_order_release);
    MockFlatWP[CleanIdx].store(0x800000ULL, std::memory_order_release);
    const uint64_t SeqBeforeSnap = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    assert(SnapshotAndClearTrackedDirtyRange(TrackBase, TrackSize, 0, DirtySnapshot, AnyDirty,
                                             [&]() noexcept { return MockFlatWP.data(); }));
    assert(AnyDirty);
    assert(GlobalGuestMemorySeq.load(std::memory_order_acquire) == SeqBeforeSnap);
    assert(MockFlatWP[DirtyIdx].load(std::memory_order_acquire) == 0);
    assert(MockFlatWP[CleanIdx].load(std::memory_order_acquire) == 0x800000ULL);
    assert(DirtySnapshot[0] == 0);
    assert(DirtySnapshot[1] == 1);
    assert(DirtySnapshot[2] == 0);
    assert(DirtySnapshot[3] == 0);

    UntrackGuestDirtyRange(TrackBase, TrackSize);
    assert(ActiveTrackedDirtyRangeCount.load() == 0);
  }

  // GlobalGuestMemorySeq seqlock parity & WasmGuestMemorySeqWriteScope / WafexBumpGuestMemoryEpoch invariance.
  {
    const uint64_t Seq0 = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    assert((Seq0 & 1ULL) == 0);
    WafexBumpGuestMemoryEpoch();
    const uint64_t Seq1 = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    assert((Seq1 & 1ULL) == 0);
    assert(Seq1 == Seq0 + 2);
    {
      WasmGuestMemorySeqWriteScope SeqScope;
      const uint64_t Odd = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      assert((Odd & 1ULL) == 1);
      assert(Odd == Seq1 + 1);
      WafexBumpGuestMemoryEpoch();
      const uint64_t OddAfterBump = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      assert((OddAfterBump & 1ULL) == 1);
      assert(OddAfterBump == Odd + 2);
    }
    const uint64_t EvenAfterScope = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    assert((EvenAfterScope & 1ULL) == 0);
    assert(EvenAfterScope == Seq1 + 4);
  }

  // Verify GuestMemory, GuestAddressSpace, and Dispatcher wiring for lock-free seqlock, saved/restored pointers, and bulk set/copy.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string GuestMemHdr = ReadFileStr(Root + "Source/Interface/Core/Runtime/GuestMemory.h");
    assert(GuestMemHdr.find("WafexGetThreadGuestMemoryPageCache") != std::string::npos);
    assert(GuestMemHdr.find("WafexMemoryBulkSet") != std::string::npos);
    assert(GuestMemHdr.find("WafexMemoryBulkCopy") != std::string::npos);

    const std::string GuestMemSrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/GuestMemory.cpp");
    assert(GuestMemSrc.find("GlobalGuestMemorySeq.fetch_add") == std::string::npos);
    assert(GuestMemSrc.find("WafexMemoryBulkSet") != std::string::npos);
    assert(GuestMemSrc.find("WafexMemoryBulkCopy") != std::string::npos);
    assert(GuestMemSrc.find("MarkFrameDirtyRange") != std::string::npos ||
           GuestMemSrc.find("MarkGuestDirtyRange") != std::string::npos);
    assert(GuestMemSrc.find("CurDst, ChunkBytes") != std::string::npos);
    assert(GuestMemSrc.find("OverlapForward") != std::string::npos);
    assert(GuestMemSrc.find("const bool IsCompat32 = (Frame->State.cs_idx & 0xfffcU) == 0x20U;") != std::string::npos);
    assert(GuestMemSrc.find("if (__builtin_expect(DstWraps32, 0))") != std::string::npos);
    assert(GuestMemSrc.find("if (__builtin_expect(DstWraps32 || SrcWraps32, 0))") != std::string::npos);
    assert(GuestMemSrc.find("CurDst = static_cast<uint32_t>(Backward ? (CurDst - ElemWidth) : (CurDst + ElemWidth));") !=
           std::string::npos);

    const std::string ExtGuestMemSrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/ExternalGuestMemory.cpp");
    assert(ExtGuestMemSrc.find("const bool IsCompat32 = (F->State.cs_idx & 0xfffcU) == 0x20U;") != std::string::npos);
    assert(ExtGuestMemSrc.find("if (__builtin_expect(DstWraps32, 0))") != std::string::npos);
    assert(ExtGuestMemSrc.find("if (__builtin_expect(DstWraps32 || SrcWraps32, 0))") != std::string::npos);
    assert(ExtGuestMemSrc.find("CurDst = static_cast<uint32_t>(Backward ? (CurDst - ElemWidth) : (CurDst + ElemWidth));") !=
           std::string::npos);

    const std::string AddressSpaceSrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/GuestAddressSpace.cpp");
    assert(AddressSpaceSrc.find("WasmGuestMemorySeqWriteScope") != std::string::npos);

    const std::string DispatcherSrc = ReadFileStr(Root + "Source/Interface/Core/Dispatcher/Dispatcher.cpp");
    assert(DispatcherSrc.find("WasmFastPathPointersScope") != std::string::npos);
    assert(DispatcherSrc.find("PrevEnterEC") != std::string::npos);
    assert(DispatcherSrc.find("GlobalGuestMemorySeq") != std::string::npos);
    assert(DispatcherSrc.find("GetOrCreateFlatReadPages") != std::string::npos);
    assert(DispatcherSrc.find("GetOrCreateFlatWritePages") != std::string::npos);

    const std::string IRCompilerSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/IRCompiler.cpp");
    assert(IRCompilerSrc.find("WasmNZCVLocal") != std::string::npos);
    assert(IRCompilerSrc.find("FlatReadPtrOffset") != std::string::npos);
    assert(IRCompilerSrc.find("FlatWritePtrOffset") != std::string::npos);
  }

  // Track invalidates the owner address space's flat write table under writer synchronization.
  {
    auto FlatWP = std::make_unique<std::atomic<uint64_t>[]>(1u << 20);
    constexpr uint64_t Base = 0x200000ULL;
    constexpr uint64_t AddressSpaceIdentity = 33;
    const size_t Page0 = static_cast<size_t>(Base >> 12);
    const size_t Page1 = Page0 + 1;
    const uint64_t SeqBefore = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    FlatWP[Page0].store(0xABCD0000ULL, std::memory_order_relaxed);
    FlatWP[Page1].store(0xABCE0000ULL, std::memory_order_relaxed);

    TrackGuestDirtyRange(Base, 0x2000, AddressSpaceIdentity, [&]() noexcept { return FlatWP.get(); });
    assert(GlobalGuestMemorySeq.load(std::memory_order_acquire) == SeqBefore + 2);
    assert(FlatWP[Page0].load(std::memory_order_acquire) == 0);
    assert(FlatWP[Page1].load(std::memory_order_acquire) == 0);

    FlatWP[Page0].store(0xABCD0000ULL, std::memory_order_relaxed);
    FlatWP[Page1].store(0xABCE0000ULL, std::memory_order_relaxed);
    const uint64_t SeqBeforeDuplicate = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    TrackGuestDirtyRange(Base, 0x2000, AddressSpaceIdentity, [&]() noexcept { return FlatWP.get(); });
    assert(GlobalGuestMemorySeq.load(std::memory_order_acquire) == SeqBeforeDuplicate);
    assert(FlatWP[Page0].load(std::memory_order_acquire) == 0);
    assert(FlatWP[Page1].load(std::memory_order_acquire) == 0);

    UntrackGuestDirtyRange(Base, 0x2000, AddressSpaceIdentity);
    assert(ActiveTrackedDirtyRangeCount.load() == 1);
    UntrackGuestDirtyRange(Base, 0x2000, AddressSpaceIdentity);
    assert(ActiveTrackedDirtyRangeCount.load() == 0);
  }

  // A new observer invalidates owner-local cache entries through the global
  // cache epoch, then tracked pages refill read-only while unrelated mappings refill writable.
  {
    WasmMemoryPageCache SelectiveCache {};
    constexpr uint64_t TrackedPage = 0x400000ULL;
    constexpr uint64_t UnrelatedPage = 0x500000ULL;
    constexpr uint64_t HostA = 0x10000000ULL;
    constexpr uint64_t HostB = 0x20000000ULL;
    constexpr uint64_t AddrId = 99;
    const uint64_t EpochBefore = GlobalGuestMemoryEpoch.load(std::memory_order_acquire);
    const uint64_t SeqBefore = GlobalGuestMemorySeq.load(std::memory_order_acquire);

    SelectiveCache.Insert(TrackedPage, HostA, 3, AddrId, SeqBefore, 2);
    SelectiveCache.Insert(UnrelatedPage, HostB, 3, AddrId, SeqBefore, 2);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 2, AddrId, SeqBefore, 1) == HostA + 8);
    assert(SelectiveCache.Lookup(UnrelatedPage + 8, 8, 2, AddrId, SeqBefore, 1) == HostB + 8);

    TrackGuestDirtyRange(TrackedPage, 0x1000, AddrId);
    assert(GlobalGuestMemoryEpoch.load(std::memory_order_acquire) == EpochBefore);
    const uint64_t SeqAfterTrack = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    assert(SeqAfterTrack == SeqBefore + 2);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == 0);
    assert(SelectiveCache.Lookup(UnrelatedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == 0);

    SelectiveCache.Insert(TrackedPage, HostA, 3, AddrId, SeqAfterTrack, 2);
    SelectiveCache.Insert(UnrelatedPage, HostB, 3, AddrId, SeqAfterTrack, 2);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 1, AddrId, SeqAfterTrack, 1) == HostA + 8);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == 0);
    assert(SelectiveCache.Lookup(UnrelatedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == HostB + 8);

    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(TrackedPage, 0x1000, AddrId, Dirty, AnyDirty));
    assert(AnyDirty);
    assert(GlobalGuestMemoryEpoch.load(std::memory_order_acquire) == EpochBefore);
    assert(GlobalGuestMemorySeq.load(std::memory_order_acquire) == SeqAfterTrack);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 1, AddrId, SeqAfterTrack, 1) == HostA + 8);
    assert(SelectiveCache.Lookup(TrackedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == 0);
    assert(SelectiveCache.Lookup(UnrelatedPage + 8, 8, 2, AddrId, SeqAfterTrack, 1) == HostB + 8);

    UntrackGuestDirtyRange(TrackedPage, 0x1000, AddrId);
  }

  // Distinct byte observers that share one page keep independent dirty state.
  {
    constexpr uint64_t Page = 0x610000ULL;
    constexpr uint64_t AddressSpaceIdentity = 404;
    constexpr uint64_t RangeA = Page + 8;
    constexpr uint64_t SizeA = 16;
    constexpr uint64_t RangeB = Page + 80;
    constexpr uint64_t SizeB = 24;
    TrackGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    TrackGuestDirtyRange(RangeB, SizeB, AddressSpaceIdentity);

    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(RangeA, SizeA, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty.size() == 1 && Dirty[0] == 1);
    assert(SnapshotAndClearTrackedDirtyRange(RangeB, SizeB, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty.size() == 1 && Dirty[0] == 1);

    MarkGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    MarkGuestDirtyRange(RangeB, SizeB, AddressSpaceIdentity);
    assert(SnapshotAndClearTrackedDirtyRange(RangeA, SizeA, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);
    assert(!IsTrackedGuestPageClean(Page, AddressSpaceIdentity));
    assert(SnapshotAndClearTrackedDirtyRange(RangeB, SizeB, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);
    assert(IsTrackedGuestPageClean(Page, AddressSpaceIdentity));

    MarkGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    assert(!SnapshotAndClearTrackedDirtyRange(RangeA + 1, SizeA - 2, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(!IsTrackedGuestPageClean(Page, AddressSpaceIdentity));
    assert(SnapshotAndClearTrackedDirtyRange(RangeA, SizeA, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);

    // Duplicate exact observers are ambiguous without a host-buffer token, so
    // neither consumes the shared dirty state until one observer unregisters.
    TrackGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    assert(!SnapshotAndClearTrackedDirtyRange(RangeA, SizeA, AddressSpaceIdentity, Dirty, AnyDirty));
    UntrackGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    assert(SnapshotAndClearTrackedDirtyRange(RangeA, SizeA, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);

    UntrackGuestDirtyRange(RangeA, SizeA, AddressSpaceIdentity);
    UntrackGuestDirtyRange(RangeB, SizeB, AddressSpaceIdentity);
  }

  // If a query overlaps a second observer with different bounds, it falls back
  // to byte comparison without consuming either observer's dirty bit.
  {
    constexpr uint64_t Page = 0x620000ULL;
    constexpr uint64_t AddressSpaceIdentity = 405;
    constexpr uint64_t LargerRange = Page + 8;
    constexpr uint64_t LargerSize = 64;
    constexpr uint64_t SmallerRange = Page + 24;
    constexpr uint64_t SmallerSize = 8;
    TrackGuestDirtyRange(LargerRange, LargerSize, AddressSpaceIdentity);
    TrackGuestDirtyRange(SmallerRange, SmallerSize, AddressSpaceIdentity);
    MarkGuestDirtyRange(LargerRange, LargerSize, AddressSpaceIdentity);
    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(!SnapshotAndClearTrackedDirtyRange(LargerRange, LargerSize, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(!IsTrackedGuestPageClean(Page, AddressSpaceIdentity));
    UntrackGuestDirtyRange(LargerRange, LargerSize, AddressSpaceIdentity);
    UntrackGuestDirtyRange(SmallerRange, SmallerSize, AddressSpaceIdentity);
  }

  // A writer snapshot waits for an in-flight checked write and its dirty mark.
  {
    constexpr uint64_t Page = 0x630000ULL;
    constexpr uint64_t AddressSpaceIdentity = 406;
    TrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty);

    std::atomic<bool> StoreEntered {false};
    std::atomic<bool> AllowStore {false};
    std::atomic<bool> SnapshotDone {false};
    std::atomic<uint32_t> StoredValue {0};
    std::thread StoreOwner([&]() {
      WasmGuestMemoryReadGuard ReadGuard(true);
      StoreEntered.store(true, std::memory_order_release);
      while (!AllowStore.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      StoredValue.store(0xA5, std::memory_order_release);
      MarkGuestDirtyRange(Page + 16, sizeof(uint32_t), AddressSpaceIdentity);
    });
    while (!StoreEntered.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    std::vector<uint8_t> ConcurrentDirty;
    bool ConcurrentAnyDirty = false;
    std::thread SnapshotOwner([&]() {
      assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity,
                                               ConcurrentDirty, ConcurrentAnyDirty));
      SnapshotDone.store(true, std::memory_order_release);
    });
    while ((GlobalGuestMemoryRWLock.WriterState.load(std::memory_order_acquire) &
            WasmGuestMemoryRWSpinLock::WriterWaitingBit) == 0) {
      std::this_thread::yield();
    }
    assert(!SnapshotDone.load(std::memory_order_acquire));
    AllowStore.store(true, std::memory_order_release);
    StoreOwner.join();
    SnapshotOwner.join();
    assert(StoredValue.load(std::memory_order_acquire) == 0xA5);
    assert(ConcurrentAnyDirty && ConcurrentDirty.size() == 1 && ConcurrentDirty[0] == 1);
    assert(GlobalGuestMemoryRWLock.IsIdle());
    UntrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
  }

  // On downstream read failure, consumed bits can be restored for retry.
  {
    constexpr uint64_t Page = 0x640000ULL;
    constexpr uint64_t AddressSpaceIdentity = 407;
    TrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty));
    MarkGuestDirtyRange(Page + 8, 1, AddressSpaceIdentity);
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);
    RestoreTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty);
    assert(!IsTrackedGuestPageClean(Page, AddressSpaceIdentity));
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && Dirty[0] == 1);
    UntrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
  }

  // Cache entries stay owner-local; Track and SnapshotAndClear invalidate them
  // through the shared epoch without dereferencing another thread's cache.
  {
    constexpr uint64_t Page = 0x650000ULL;
    constexpr uint64_t HostPage = 0x780000ULL;
    constexpr uint64_t AddressSpaceIdentity = 408;
    std::atomic<bool> Ready {false};
    std::atomic<bool> Continue {false};
    std::atomic<bool> OwnerObservedMiss {false};
    std::thread CacheOwner([&]() {
      WasmMemoryPageCache OwnerCache {};
      const uint64_t BeforeTrack = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      OwnerCache.Insert(Page, HostPage, 3, AddressSpaceIdentity, BeforeTrack, 2);
      Ready.store(true, std::memory_order_release);
      while (!Continue.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      const uint64_t CurrentSeq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      const bool Miss = OwnerCache.Lookup(Page + 8, 8, 2, AddressSpaceIdentity, CurrentSeq) == 0;
      OwnerCache.Insert(Page, HostPage, 3, AddressSpaceIdentity, CurrentSeq, 2);
      OwnerObservedMiss.store(Miss && OwnerCache.Lookup(Page + 8, 8, 2, AddressSpaceIdentity, CurrentSeq) == 0,
                              std::memory_order_release);
    });
    while (!Ready.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    TrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
    std::vector<uint8_t> Cleared;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Cleared, AnyDirty));
    assert(AnyDirty);
    Continue.store(true, std::memory_order_release);
    CacheOwner.join();
    assert(OwnerObservedMiss.load(std::memory_order_acquire));
    UntrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
  }

  // WasmGuestMemoryJitReadScope holds a reader stripe, allows nested ReadGuard
  // without extra lock traffic, auto-suspends around WriterGuard without
  // self-deadlock, and excludes concurrent writers on another thread.
  {
    assert(GlobalGuestMemoryRWLock.IsIdle());
    {
      WasmGuestMemoryJitReadScope JitRead;
      assert(!GlobalGuestMemoryRWLock.IsIdle());
      {
        WasmGuestMemoryReadGuard NestedRead;
        assert(ThreadJitReaderLockState.Depth == 1);
      }
      assert(ThreadJitReaderLockState.Depth == 1);
      {
        // Self-acquire of WriterGuard suspends and restores the JIT reader stripe.
        WasmGuestMemoryWriterGuard Writer;
        assert(ThreadJitReaderLockState.Depth == 0);
      }
      assert(ThreadJitReaderLockState.Depth == 1);
      assert(!GlobalGuestMemoryRWLock.IsIdle());

      // Concurrent writer on another thread blocks until SuspendJitReadScope releases.
      std::atomic<bool> WriterStarted {false};
      std::atomic<bool> WriterEntered {false};
      std::thread OtherWriter([&]() {
        WriterStarted.store(true, std::memory_order_release);
        WasmGuestMemoryWriterGuard Writer;
        WriterEntered.store(true, std::memory_order_release);
      });
      while (!WriterStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      while ((GlobalGuestMemoryRWLock.WriterState.load(std::memory_order_acquire) &
              WasmGuestMemoryRWSpinLock::WriterWaitingBit) == 0) {
        std::this_thread::yield();
      }
      assert(!WriterEntered.load(std::memory_order_acquire));
      {
        WasmGuestMemorySuspendJitReadScope Suspend;
        OtherWriter.join();
        assert(WriterEntered.load(std::memory_order_acquire));
      }
      assert(ThreadJitReaderLockState.Depth == 1);
    }
    assert(GlobalGuestMemoryRWLock.IsIdle());
  }

  // D2-v2: WasmGuestMemorySuspendJitReadScope clears ActivePageCache and
  // updates FrameSeqReadTagSlot if GlobalGuestMemorySeq changes while suspended.
  {
    WasmMemoryPageCache Cache {};
    const uint64_t Seq0 = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    Cache.Insert(0x10000ULL, 0x500000ULL, 3, 777, Seq0, 1);
    assert(Cache.LocalEpoch == Seq0);
    uint64_t FrameSeqReadTag = (Seq0 << 32) | 1ULL;
    {
      WasmGuestMemoryJitReadScope JitRead;
      ThreadJitReaderLockState.ActivePageCache = &Cache;
      ThreadJitReaderLockState.FrameSeqReadTagSlot = &FrameSeqReadTag;
      {
        WasmGuestMemorySuspendJitReadScope Suspend;
        WafexBumpGuestMemoryEpoch();
      }
      const uint64_t Seq1 = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      assert(Seq1 == Seq0 + 2);
      assert(Cache.LocalEpoch == 0);
      assert(Cache.Entries[WasmMemoryPageCache::Index(0x10000ULL)].GuestPage == 0);
      assert(FrameSeqReadTag == ((Seq1 << 32) | 1ULL));
      ThreadJitReaderLockState.ActivePageCache = nullptr;
      ThreadJitReaderLockState.FrameSeqReadTagSlot = nullptr;
    }
  }

  // Bit-0 FlatWritePages + FlatDirtyFlags inline dirty tracking:
  // SnapshotAndClear consumes FlatDirtyFlags while preserving the tagged
  // FlatWritePages entry; adding a second observer or untracking flushes
  // FlatDirtyFlags and clears FlatWritePages.
  {
    constexpr uint64_t Base = 0x10000ULL; // page index 16
    constexpr size_t PageIdx = static_cast<size_t>(Base >> WasmMemoryPageShift);
    constexpr uint64_t HostPage = 0x500000ULL;
    constexpr uint64_t AddressSpaceIdentity = 409;
    std::vector<std::atomic<uint64_t>> WritePages(64);
    std::vector<std::atomic<uint8_t>> DirtyFlags(64);
    auto GetWP = [&]() noexcept { return WritePages.data(); };
    auto GetDF = [&]() noexcept { return DirtyFlags.data(); };

    TrackGuestDirtyRange(Base, 2 * WasmMemoryPageSize, AddressSpaceIdentity, GetWP, GetDF);
    {
      TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
      assert(CanUseFlatDirtyFlagLocked(AddressSpaceIdentity, Base));
      assert(CanUseFlatDirtyFlagLocked(AddressSpaceIdentity, Base + WasmMemoryPageSize));
      assert(!CanUseFlatDirtyFlagLocked(AddressSpaceIdentity, Base + 2 * WasmMemoryPageSize));
    }

    // Drain initial dirty state, then simulate Bit-0 tagged FlatWritePages entry.
    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(Base, 2 * WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty, GetWP, GetDF));
    assert(AnyDirty && Dirty.size() == 2 && Dirty[0] == 1 && Dirty[1] == 1);

    WritePages[PageIdx].store(HostPage | FlatWritePageTrackedBit, std::memory_order_release);
    DirtyFlags[PageIdx].store(1, std::memory_order_release);

    assert(SnapshotAndClearTrackedDirtyRange(Base, 2 * WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty, GetWP, GetDF));
    assert(AnyDirty && Dirty.size() == 2 && Dirty[0] == 1 && Dirty[1] == 0);
    assert(DirtyFlags[PageIdx].load(std::memory_order_acquire) == 0);
    assert(WritePages[PageIdx].load(std::memory_order_acquire) == (HostPage | FlatWritePageTrackedBit));

    // Clean snapshot sees no dirty pages.
    assert(SnapshotAndClearTrackedDirtyRange(Base, 2 * WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty, GetWP, GetDF));
    assert(!AnyDirty && Dirty[0] == 0 && Dirty[1] == 0);

    // Inline write followed by overlapping observer flushes dirty bit and clears FlatWritePages.
    DirtyFlags[PageIdx + 1].store(1, std::memory_order_release);
    WritePages[PageIdx + 1].store((HostPage + WasmMemoryPageSize) | FlatWritePageTrackedBit, std::memory_order_release);
    TrackGuestDirtyRange(Base + WasmMemoryPageSize, WasmMemoryPageSize, AddressSpaceIdentity, GetWP, GetDF);
    assert(DirtyFlags[PageIdx + 1].load(std::memory_order_acquire) == 0);
    assert(WritePages[PageIdx + 1].load(std::memory_order_acquire) == 0);
    {
      TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
      assert(CanUseFlatDirtyFlagLocked(AddressSpaceIdentity, Base));
      assert(!CanUseFlatDirtyFlagLocked(AddressSpaceIdentity, Base + WasmMemoryPageSize));
    }

    UntrackGuestDirtyRange(Base + WasmMemoryPageSize, WasmMemoryPageSize, AddressSpaceIdentity, GetWP, GetDF);
    UntrackGuestDirtyRange(Base, 2 * WasmMemoryPageSize, AddressSpaceIdentity, GetWP, GetDF);
    assert(WritePages[PageIdx].load(std::memory_order_acquire) == 0);
  }

  // Dirty bit must be published before a concurrent guest store becomes visible,
  // and WasmGuestMemoryRWSpinLock must preserve reader/writer mutual exclusion.
  {
    constexpr uint64_t Page = 0x640000ULL;
    constexpr uint64_t AddressSpaceIdentity = 407;
    constexpr uint32_t Iterations = 50000;
    TrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
    std::vector<uint8_t> Dirty;
    bool AnyDirty = false;
    assert(SnapshotAndClearTrackedDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity, Dirty, AnyDirty));
    assert(AnyDirty && IsTrackedGuestPageClean(Page, AddressSpaceIdentity));

    std::atomic<uint32_t> Seq {0};
    std::atomic<uint32_t> Done {0};
    std::atomic<uint32_t> ObservedCleanAfterWrite {0};
    std::thread Writer([&]() {
      for (uint32_t i = 1; i <= Iterations; ++i) {
        WasmGuestMemoryReadGuard ReadGuard;
        bool WasTracked = false;
        (void)MarkGuestDirtyRangeUnderReadLock(Page, sizeof(uint32_t), AddressSpaceIdentity, WasTracked);
        assert(WasTracked);
        Seq.store(i, std::memory_order_release);
      }
      Done.store(1, std::memory_order_release);
    });
    std::thread Observer([&]() {
      uint32_t LastSeen = 0;
      while (Done.load(std::memory_order_acquire) == 0 || Seq.load(std::memory_order_acquire) != LastSeen) {
        const uint32_t Seen = Seq.load(std::memory_order_acquire);
        if (Seen != LastSeen) {
          LastSeen = Seen;
          if (IsTrackedGuestPageClean(Page, AddressSpaceIdentity)) {
            ObservedCleanAfterWrite.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
    Writer.join();
    Observer.join();
    assert(ObservedCleanAfterWrite.load() == 0);
    UntrackGuestDirtyRange(Page, WasmMemoryPageSize, AddressSpaceIdentity);
  }
  {
    WasmGuestMemoryRWSpinLock Lock;
    std::atomic<int32_t> ActiveReaders {0};
    std::atomic<int32_t> ActiveWriters {0};
    std::atomic<uint32_t> Violations {0};
    std::atomic<bool> Stop {false};
    constexpr uint32_t WriterIters = 10000;
    std::thread R1([&]() {
      while (!Stop.load(std::memory_order_relaxed)) {
        const size_t S = Lock.LockRead();
        if (ActiveWriters.load(std::memory_order_relaxed) != 0) {
          Violations.fetch_add(1, std::memory_order_relaxed);
        }
        ActiveReaders.fetch_add(1, std::memory_order_relaxed);
        ActiveReaders.fetch_sub(1, std::memory_order_relaxed);
        Lock.UnlockRead(S);
      }
    });
    std::thread R2([&]() {
      while (!Stop.load(std::memory_order_relaxed)) {
        const size_t S = Lock.LockRead();
        if (ActiveWriters.load(std::memory_order_relaxed) != 0) {
          Violations.fetch_add(1, std::memory_order_relaxed);
        }
        ActiveReaders.fetch_add(1, std::memory_order_relaxed);
        ActiveReaders.fetch_sub(1, std::memory_order_relaxed);
        Lock.UnlockRead(S);
      }
    });
    std::thread W([&]() {
      for (uint32_t i = 0; i < WriterIters; ++i) {
        Lock.LockWrite();
        const int32_t WPrev = ActiveWriters.fetch_add(1, std::memory_order_relaxed);
        if (WPrev != 0 || ActiveReaders.load(std::memory_order_relaxed) != 0) {
          Violations.fetch_add(1, std::memory_order_relaxed);
        }
        ActiveWriters.fetch_sub(1, std::memory_order_relaxed);
        Lock.UnlockWrite();
      }
      Stop.store(true, std::memory_order_relaxed);
    });
    W.join();
    R1.join();
    R2.join();
    assert(Violations.load() == 0);
  }

  return 0;
}
