// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define WAFEX_TEST_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WAFEX_TEST_HAS_ASAN 1
#else
#define WAFEX_TEST_HAS_ASAN 0
#endif
#else
#define WAFEX_TEST_HAS_ASAN 0
#endif

#if !WAFEX_TEST_HAS_ASAN
static thread_local bool g_count_allocs = false;
static thread_local uint64_t g_alloc_count = 0;

__attribute__((noinline)) void* operator new(std::size_t Size) {
  if (g_count_allocs) {
    ++g_alloc_count;
  }
  if (void* P = std::malloc(Size ? Size : 1U)) {
    return P;
  }
  throw std::bad_alloc();
}
__attribute__((noinline)) void* operator new[](std::size_t Size) { return ::operator new(Size); }
__attribute__((noinline)) void operator delete(void* P) noexcept { std::free(P); }
__attribute__((noinline)) void operator delete[](void* P) noexcept { std::free(P); }
__attribute__((noinline)) void operator delete(void* P, std::size_t) noexcept { std::free(P); }
__attribute__((noinline)) void operator delete[](void* P, std::size_t) noexcept { std::free(P); }
#endif

namespace {

using namespace Wafex::GuestIR;

ColdFrontendReuseKey MakeBaseKey() {
  ColdFrontendReuseKey K {};
  K.GuestArch = 1U;
  K.EntryPC = 0x401000ULL;
  K.BasePC = 0x401000ULL;
  K.RegionCodeSize = 8U;
  K.DecodedBytes = 8U;
  K.HasPage2 = false;
  K.Page2Base = 0ULL;
  K.Page2Size = 0U;
  K.GuestBytes = {0x48, 0x89, 0xD8, 0x48, 0x83, 0xC0, 0x01, 0xC3};
  K.MaxInstructions = 64U;
  K.Compat32 = false;
  K.EnableMultiblock = false;
  K.EnableTailChaining = true;
  K.HoistFastMemHelpers = true;
  K.ElideStraightlineBudgetCheck = false;
  K.InlineExternalTLB = true;
  K.ReadOnlyMemory = false;
  K.TrapFlagOrSingleStep = false;
  K.AddressMode = 1U;
  K.DispatchMode = 2U;
  K.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
  K.CodePageEpoch = 42ULL;
  K.PageAuthFlags = 0x5ULL; // R|X
  K.SessionId = 7ULL;
  return K;
}

ColdFrontendArtifact MakeBaseArtifact(uint64_t PageAuthFlags = 0x5ULL) {
  ColdFrontendArtifact A {};
  A.DecodedInstructions = 3U;
  A.DecodedBytes = 8U;
  A.ExactExceptionBoundaryPC = 0x401007ULL;
  A.PageAuthFlags = PageAuthFlags;
  A.HasTrailingPartialInsn = false;
  A.WasPostRA = false;
  A.Payload = {0xCA, 0xFE, 0xBA, 0xBE, 0x11, 0x22, 0x33, 0x44};
  return A;
}

void TestPositiveOneShotFallback() {
  ColdFrontendReuseCache Cache;
  const auto StoreKey = MakeBaseKey();
  const auto Art = MakeBaseArtifact();
  assert(Cache.Store(StoreKey, Art));
  assert(Cache.Size() == 1U);

  auto QueryKey = StoreKey;
  QueryKey.RegionKind = FrontendRegionKind::SingleBlockJIT;

  // Peek does not consume the entry or mutate stats.
  ColdFrontendArtifact Peeked {};
  ReuseRejectReason Reason = ReuseRejectReason::CacheMiss;
  assert(Cache.Peek(QueryKey, Peeked, Reason));
  assert(Reason == ReuseRejectReason::None);
  assert(Peeked.Payload == Art.Payload);
  assert(Peeked.DecodedInstructions == 3U);
  assert(Peeked.DecodedBytes == 8U);
  assert(Peeked.ExactExceptionBoundaryPC == 0x401007ULL);
  assert(Peeked.PageAuthFlags == 0x5ULL);
  assert(Cache.Size() == 1U);
  assert(Cache.Stats().Hits == 0U);

  // First Take succeeds and consumes the entry.
  ColdFrontendArtifact Taken {};
  assert(Cache.Take(QueryKey, Taken, Reason));
  assert(Reason == ReuseRejectReason::None);
  assert(Taken.Payload == Art.Payload);
  assert(Taken.DecodedInstructions == 3U);
  assert(Taken.ExactExceptionBoundaryPC == 0x401007ULL);
  assert(Taken.PageAuthFlags == 0x5ULL);
  assert(!Taken.HasTrailingPartialInsn);
  assert(!Taken.WasPostRA);
  assert(Cache.Size() == 0U);
  assert(Cache.Stats().Hits == 1U);

  // Second Take must miss (one-shot consumption).
  ColdFrontendArtifact Taken2 {};
  Taken2.Payload = {0xAA};
  assert(!Cache.Take(QueryKey, Taken2, Reason));
  assert(Reason == ReuseRejectReason::CacheMiss);
  assert(Taken2.Payload == std::vector<uint8_t>({0xAA})); // untouched
  assert(Cache.Stats().Misses == 1U);
}

void TestAntiMasqueradeMultiblock() {
  // SingleBlockColdProbe MUST NEVER be reused as MultiBlockJIT.
  {
    ColdFrontendReuseCache Cache;
    const auto StoreKey = MakeBaseKey();
    assert(Cache.Store(StoreKey, MakeBaseArtifact()));

    auto Q = StoreKey;
    Q.EnableMultiblock = true;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    assert(Cache.Stats().RejectMultiblock == 1U);

    // Also reject when EnableMultiblock flips alone.
    auto Q2 = StoreKey;
    Q2.EnableMultiblock = true;
    assert(!Cache.Take(Q2, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    assert(Cache.Stats().RejectMultiblock == 2U);

    // Also reject when RegionKind flips alone.
    auto Q3 = StoreKey;
    Q3.RegionKind = FrontendRegionKind::MultiBlockJIT;
    assert(!Cache.Take(Q3, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    assert(Cache.Stats().RejectMultiblock == 3U);
  }

  // MultiBlockJIT MUST NEVER be reused as SingleBlockColdProbe or SingleBlockJIT.
  {
    ColdFrontendReuseCache Cache;
    auto StoreKey = MakeBaseKey();
    StoreKey.EnableMultiblock = true;
    StoreKey.RegionKind = FrontendRegionKind::MultiBlockJIT;
    assert(Cache.Store(StoreKey, MakeBaseArtifact()));

    auto Q = StoreKey;
    Q.EnableMultiblock = false;
    Q.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);

    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    assert(Cache.Stats().RejectMultiblock == 2U);
  }

  // Pure compatibility matrix sanity.
  assert(ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::SingleBlockColdProbe, false,
      FrontendRegionKind::SingleBlockJIT, false));
  assert(!ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::SingleBlockColdProbe, false,
      FrontendRegionKind::MultiBlockJIT, true));
  assert(!ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::MultiBlockJIT, true,
      FrontendRegionKind::SingleBlockColdProbe, false));
  assert(ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::MultiBlockJIT, true,
      FrontendRegionKind::MultiBlockJIT, true));
  assert(ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::SingleBlockColdProbe, false,
      FrontendRegionKind::MultiBlockJIT, true, true));
  assert(!ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::SingleBlockColdProbe, false,
      FrontendRegionKind::MultiBlockJIT, true, false));
  assert(!ColdFrontendReuseCache::IsRegionKindCompatible(
      FrontendRegionKind::SingleBlockJIT, false,
      FrontendRegionKind::MultiBlockJIT, true, true));
}

void TestCommonFrontendCrossModeReuse() {
  // Positive: provably closed SingleBlockColdProbe (backend flags OFF)
  // reuses common frontend IR for MultiBlockJIT (backend flags ON),
  // while strict Take STILL rejects.
  {
    ColdFrontendReuseCache Cache;
    auto S = MakeBaseKey();
    S.EnableMultiblock = false;
    S.MultiblockClosed = true;
    S.EnableTailChaining = false;
    S.HoistFastMemHelpers = false;
    S.InlineExternalTLB = false;
    S.ElideStraightlineBudgetCheck = false;
    S.AddressMode = 0U;
    S.DispatchMode = 1U;
    assert(Cache.Store(S, MakeBaseArtifact()));

    auto Q = S;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    Q.EnableMultiblock = true;
    Q.EnableTailChaining = true;
    Q.HoistFastMemHelpers = true;
    Q.InlineExternalTLB = true;
    Q.AddressMode = 1U;
    Q.DispatchMode = 2U;

    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    assert(Cache.Size() == 1U);

    assert(Cache.PeekCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Cache.Size() == 1U);

    assert(Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Cache.Size() == 0U);
    assert(Cache.Stats().Hits == 1U);

    assert(!Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::CacheMiss);
  }

  // Negative: open block (MultiblockClosed == false) MUST reject cross-mode.
  {
    ColdFrontendReuseCache Cache;
    auto S = MakeBaseKey();
    S.EnableMultiblock = false;
    S.MultiblockClosed = false;
    assert(Cache.Store(S, MakeBaseArtifact()));
    auto Q = S;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    Q.EnableMultiblock = true;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
  }

  // Negative: ALL frontend dimensions MUST still reject in TakeCommonFrontend.
  auto AssertCFReject = [](const ColdFrontendReuseKey& S,
                           const ColdFrontendReuseKey& Q,
                           ReuseRejectReason Expected) {
    ColdFrontendReuseCache Cache;
    assert(Cache.Store(S, MakeBaseArtifact(S.PageAuthFlags)));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == Expected);
  };
  auto S = MakeBaseKey();
  S.MultiblockClosed = true;
  S.EnableTailChaining = false;
  auto MakeCFQ = [&]() {
    auto Q = S;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    Q.EnableMultiblock = true;
    Q.EnableTailChaining = true;
    return Q;
  };
  { auto Q = MakeCFQ(); Q.SessionId += 1ULL; AssertCFReject(S, Q, ReuseRejectReason::SessionMismatch); }
  { auto Q = MakeCFQ(); Q.GuestArch ^= 1U; AssertCFReject(S, Q, ReuseRejectReason::ArchMismatch); }
  { auto Q = MakeCFQ(); Q.EntryPC += 1ULL; AssertCFReject(S, Q, ReuseRejectReason::BoundaryMismatch); }
  { auto Q = MakeCFQ(); Q.BasePC += 0x1000ULL; AssertCFReject(S, Q, ReuseRejectReason::BoundaryMismatch); }
  { auto Q = MakeCFQ(); Q.MaxInstructions += 1U; AssertCFReject(S, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeCFQ(); Q.Compat32 = !Q.Compat32; AssertCFReject(S, Q, ReuseRejectReason::OptionsMismatch); }
  // ReadOnlyMemory mismatch MUST still reject on probe-to-probe common-frontend lookup.
  {
    auto QProbe = S;
    QProbe.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    QProbe.ReadOnlyMemory = !QProbe.ReadOnlyMemory;
    AssertCFReject(S, QProbe, ReuseRejectReason::OptionsMismatch);
  }
  { auto Q = MakeCFQ(); Q.TrapFlagOrSingleStep = !Q.TrapFlagOrSingleStep; AssertCFReject(S, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeCFQ(); Q.PageAuthFlags = 0x7ULL; AssertCFReject(S, Q, ReuseRejectReason::PageAuthMismatch); }
  { auto Q = MakeCFQ(); Q.CodePageEpoch += 1ULL; AssertCFReject(S, Q, ReuseRejectReason::EpochMismatch); }
  { auto Q = MakeCFQ(); Q.GuestBytes[0] ^= 0x01U; AssertCFReject(S, Q, ReuseRejectReason::BytesMismatch); }
}

void TestByteTamper() {
  ColdFrontendReuseCache Cache;
  const auto StoreKey = MakeBaseKey();
  assert(Cache.Store(StoreKey, MakeBaseArtifact()));

  for (size_t I = 0; I < StoreKey.GuestBytes.size(); ++I) {
    auto Q = StoreKey;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.GuestBytes[I] ^= 0x01U; // 1-bit flip
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::BytesMismatch);
  }
  assert(Cache.Stats().RejectBytes == StoreKey.GuestBytes.size());
  assert(Cache.Size() == 1U); // failed Take must not consume entry
}

void TestBoundaryAndOptionMismatches() {
  auto AssertReject = [](const ColdFrontendReuseKey& StoreKey,
                         const ColdFrontendReuseKey& QueryKey,
                         ReuseRejectReason Expected) {
    ColdFrontendReuseCache Cache;
    assert(Cache.Store(StoreKey, MakeBaseArtifact(StoreKey.PageAuthFlags)));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(QueryKey, Out, R));
    assert(R == Expected);
  };

  const auto Base = MakeBaseKey();
  auto MakeQ = [&]() {
    auto Q = Base;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    return Q;
  };

  // Arch
  { auto Q = MakeQ(); Q.GuestArch ^= 1U; AssertReject(Base, Q, ReuseRejectReason::ArchMismatch); }

  // Boundaries
  { auto Q = MakeQ(); Q.EntryPC += 1ULL; AssertReject(Base, Q, ReuseRejectReason::BoundaryMismatch); }
  { auto Q = MakeQ(); Q.BasePC += 0x1000ULL; AssertReject(Base, Q, ReuseRejectReason::BoundaryMismatch); }
  {
    auto Q = MakeQ();
    Q.RegionCodeSize -= 1U;
    Q.GuestBytes.pop_back();
    AssertReject(Base, Q, ReuseRejectReason::BoundaryMismatch);
  }
  { auto Q = MakeQ(); Q.DecodedBytes -= 1U; AssertReject(Base, Q, ReuseRejectReason::BoundaryMismatch); }
  {
    auto Q = MakeQ();
    Q.HasPage2 = true;
    Q.Page2Base = 0x402000ULL;
    Q.Page2Size = 4U;
    AssertReject(Base, Q, ReuseRejectReason::BoundaryMismatch);
  }
  {
    auto S = Base;
    S.HasPage2 = true;
    S.Page2Base = 0x402000ULL;
    S.Page2Size = 4U;
    auto Q = S;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.Page2Base = 0x403000ULL;
    AssertReject(S, Q, ReuseRejectReason::BoundaryMismatch);
    Q.Page2Base = 0x402000ULL;
    Q.Page2Size = 8U;
    AssertReject(S, Q, ReuseRejectReason::BoundaryMismatch);
  }

  // Individual compile options
  { auto Q = MakeQ(); Q.MaxInstructions += 1U; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.Compat32 = !Q.Compat32; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.EnableTailChaining = !Q.EnableTailChaining; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.HoistFastMemHelpers = !Q.HoistFastMemHelpers; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.ElideStraightlineBudgetCheck = !Q.ElideStraightlineBudgetCheck; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.InlineExternalTLB = !Q.InlineExternalTLB; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.ReadOnlyMemory = !Q.ReadOnlyMemory; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.TrapFlagOrSingleStep = !Q.TrapFlagOrSingleStep; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.AddressMode ^= 1U; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
  { auto Q = MakeQ(); Q.DispatchMode ^= 1U; AssertReject(Base, Q, ReuseRejectReason::OptionsMismatch); }
}

void TestAuthEpochSessionAndInvalidation() {
  // PageAuthFlags, CodePageEpoch, SessionId mismatches
  {
    ColdFrontendReuseCache Cache;
    const auto S = MakeBaseKey();
    assert(Cache.Store(S, MakeBaseArtifact()));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;

    auto QAuth = S;
    QAuth.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QAuth.PageAuthFlags = 0x7ULL; // R|W|X instead of R|X
    assert(!Cache.Take(QAuth, Out, R));
    assert(R == ReuseRejectReason::PageAuthMismatch);
    assert(Cache.Stats().RejectPageAuth == 1U);

    auto QEpoch = S;
    QEpoch.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QEpoch.CodePageEpoch = 43ULL;
    assert(!Cache.Take(QEpoch, Out, R));
    assert(R == ReuseRejectReason::EpochMismatch);
    assert(Cache.Stats().RejectEpoch == 1U);

    auto QSession = S;
    QSession.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QSession.SessionId = 99ULL;
    assert(!Cache.Take(QSession, Out, R));
    assert(R == ReuseRejectReason::SessionMismatch);
    assert(Cache.Stats().RejectSession == 1U);
  }

  // Same-session preference when two sessions share EntryPC
  {
    ColdFrontendReuseCache Cache;
    auto S1 = MakeBaseKey();
    S1.SessionId = 1ULL;
    auto A1 = MakeBaseArtifact();
    A1.Payload = {0x01};
    auto S2 = MakeBaseKey();
    S2.SessionId = 2ULL;
    auto A2 = MakeBaseArtifact();
    A2.Payload = {0x02};
    assert(Cache.Store(S1, A1));
    assert(Cache.Store(S2, A2)); // S2 is now MRU

    auto Q1 = S1;
    Q1.RegionKind = FrontendRegionKind::SingleBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    assert(Cache.Take(Q1, Out, R));
    assert(Out.Payload == std::vector<uint8_t>({0x01}));
    assert(Cache.Size() == 1U);
  }

  // InvalidateBeforeEpoch
  {
    ColdFrontendReuseCache Cache;
    auto K1 = MakeBaseKey(); K1.EntryPC = 0x1000ULL; K1.BasePC = 0x1000ULL; K1.CodePageEpoch = 10ULL;
    auto K2 = MakeBaseKey(); K2.EntryPC = 0x2000ULL; K2.BasePC = 0x2000ULL; K2.CodePageEpoch = 20ULL;
    assert(Cache.Store(K1, MakeBaseArtifact()));
    assert(Cache.Store(K2, MakeBaseArtifact()));
    assert(Cache.InvalidateBeforeEpoch(15ULL) == 1U);
    assert(Cache.Size() == 1U);
    assert(Cache.Stats().Invalidations == 1U);
  }

  // InvalidateByPageRange (incl. Page2 SMC and uint64_t overflow safety)
  {
    ColdFrontendReuseCache Cache;
    auto K = MakeBaseKey();
    K.EntryPC = 0x401ff8ULL;
    K.BasePC = 0x401ff8ULL;
    K.HasPage2 = true;
    K.Page2Base = 0x402000ULL;
    K.Page2Size = 4U;
    assert(Cache.Store(K, MakeBaseArtifact()));
    assert(Cache.InvalidateByPageRange(0x402000ULL, 4096ULL) == 1U);
    assert(Cache.Size() == 0U);

    // Overflow-safe upper-edge range
    auto KHi = MakeBaseKey();
    KHi.EntryPC = std::numeric_limits<uint64_t>::max() - 7ULL;
    KHi.BasePC = std::numeric_limits<uint64_t>::max() - 7ULL;
    assert(Cache.Store(KHi, MakeBaseArtifact()));
    assert(Cache.InvalidateByPageRange(std::numeric_limits<uint64_t>::max() - 3ULL, 16ULL) == 1U);
    assert(Cache.Size() == 0U);
  }

  // InvalidateByPC, InvalidateSession, InvalidateAll
  {
    ColdFrontendReuseCache Cache;
    auto K1 = MakeBaseKey(); K1.SessionId = 1ULL;
    auto K2 = MakeBaseKey(); K2.SessionId = 2ULL; K2.EntryPC = 0x500000ULL; K2.BasePC = 0x500000ULL;
    assert(Cache.Store(K1, MakeBaseArtifact()));
    assert(Cache.Store(K2, MakeBaseArtifact()));
    assert(Cache.InvalidateByPC(0x401003ULL) == 1U);
    assert(Cache.Size() == 1U);
    assert(Cache.InvalidateSession(2ULL) == 1U);
    assert(Cache.Size() == 0U);
    assert(Cache.Store(K1, MakeBaseArtifact()));
    assert(Cache.InvalidateAll() == 1U);
    assert(Cache.Size() == 0U);
  }

  // Artifact PageAuthFlags mismatch rejected at Store
  {
    ColdFrontendReuseCache Cache;
    const auto K = MakeBaseKey();
    auto BadArt = MakeBaseArtifact(0x1ULL);
    assert(!Cache.Store(K, BadArt));
    assert(Cache.Size() == 0U);
  }
}

void TestMaxInstructionsEquivalence() {
  auto Make32Key = []() {
    auto K = MakeBaseKey();
    K.MaxInstructions = 32U;
    K.BudgetContextSafe = true;
    K.BudgetMemoryPages = 16ULL;
    K.EnableMultiblock = false;
    K.MultiblockClosed = true;
    K.EnableTailChaining = false;
    K.HoistFastMemHelpers = false;
    K.InlineExternalTLB = false;
    return K;
  };
  auto Make32Artifact = []() {
    auto A = MakeBaseArtifact();
    A.DecodedInstructions = 3U;
    A.HasTrailingPartialInsn = false;
    A.WasPostRA = true;
    A.MultiblockClosed = true;
    A.ProducerMaxInstructions = 32U;
    return A;
  };
  auto Make64Query = [](const ColdFrontendReuseKey& S) {
    auto Q = S;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    Q.EnableMultiblock = true;
    Q.EnableTailChaining = true;
    Q.HoistFastMemHelpers = true;
    Q.InlineExternalTLB = true;
    Q.MaxInstructions = 64U;
    return Q;
  };

  // Positive: narrow 32 -> 64 proof simulating WafexProbeReadOnlyColdSnapshot
  // (ReadOnlyMemory=true, 32, mb=false, tc=false, hoist=false, tlb=false, addr=0)
  // -> production MultiBlockJIT fallback (ReadOnlyMemory=false, 64, mb=true,
  // tc=true, hoist=true, tlb=true, addr=1). Strict Take MUST still reject.
  {
    ColdFrontendReuseCache Cache;
    auto S = Make32Key();
    S.ReadOnlyMemory = true;
    S.AddressMode = 0U;
    S.ElideStraightlineBudgetCheck = false;
    assert(Cache.Store(S, Make32Artifact()));
    auto Q = Make64Query(S);
    Q.ReadOnlyMemory = false;
    Q.AddressMode = 1U;
    Q.ElideStraightlineBudgetCheck = true;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
    auto QStrictRo = S;
    QStrictRo.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QStrictRo.ReadOnlyMemory = false;
    assert(!Cache.Take(QStrictRo, Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
    assert(Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Cache.Size() == 0U);
  }

  // Negative: 32 -> 65 or 64 -> 32 are NOT allowed (strictly narrow 32 -> 64).
  {
    ColdFrontendReuseCache Cache;
    const auto S = Make32Key();
    assert(Cache.Store(S, Make32Artifact()));
    auto Q65 = Make64Query(S); Q65.MaxInstructions = 65U;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Q65, Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
  }

  // Negative: consumer BudgetContextSafe == false or BudgetMemoryPages drift.
  {
    ColdFrontendReuseCache Cache;
    const auto S = Make32Key();
    assert(Cache.Store(S, Make32Artifact()));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    auto QUnsafe = Make64Query(S); QUnsafe.BudgetContextSafe = false;
    assert(!Cache.TakeCommonFrontend(QUnsafe, Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
    auto QPages = Make64Query(S); QPages.BudgetMemoryPages = 32ULL;
    assert(!Cache.TakeCommonFrontend(QPages, Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
  }

  // Negative: ProducerMaxInstructions missing (e.g. numeric jump) rejects.
  {
    ColdFrontendReuseCache Cache;
    const auto S = Make32Key();
    auto A = Make32Artifact(); A.ProducerMaxInstructions = 0U;
    assert(Cache.Store(S, A));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Make64Query(S), Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
  }

  // Negative: Store rejects forged ProducerMaxInstructions on 32-insn cutoff,
  // trailing partial insn, non-PostRA, DecodedInstructions==0, or !BudgetContextSafe.
  {
    ColdFrontendReuseCache Cache;
    const auto S = Make32Key();
    auto ACut = Make32Artifact(); ACut.DecodedInstructions = 32U;
    assert(!Cache.Store(S, ACut));
    auto APart = Make32Artifact(); APart.HasTrailingPartialInsn = true;
    assert(!Cache.Store(S, APart));
    auto APre = Make32Artifact(); APre.WasPostRA = false;
    assert(!Cache.Store(S, APre));
    auto AZero = Make32Artifact(); AZero.DecodedInstructions = 0U;
    assert(!Cache.Store(S, AZero));
    auto SUnsafe = S; SUnsafe.BudgetContextSafe = false;
    assert(!Cache.Store(SUnsafe, Make32Artifact()));
  }

  // Negative: honest 32-insn cutoff (ProducerMaxInstructions==0) rejects 32 -> 64.
  {
    ColdFrontendReuseCache Cache;
    const auto S = Make32Key();
    auto A = MakeBaseArtifact();
    A.DecodedInstructions = 32U;
    A.WasPostRA = true;
    A.MultiblockClosed = true;
    A.ProducerMaxInstructions = 0U;
    assert(Cache.Store(S, A));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Make64Query(S), Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);
  }

  // Negative: open block (!MultiblockClosed) MUST reject 32 -> 64.
  {
    ColdFrontendReuseCache Cache;
    auto S = Make32Key(); S.MultiblockClosed = false;
    auto A = Make32Artifact(); A.MultiblockClosed = false; A.ProducerMaxInstructions = 0U;
    assert(Cache.Store(S, A));
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.TakeCommonFrontend(Make64Query(S), Out, R));
    assert(R == ReuseRejectReason::MultiblockMismatch);
  }
}

void TestPcBloomNoFalseNegatives() {
  ColdFrontendReuseCache Cache(4U);
  assert(!Cache.HasEntryForGuestPC(0x401000ULL));
  for (uint64_t I = 0; I < 64ULL; ++I) {
    auto K = MakeBaseKey();
    K.EntryPC = 0x200000ULL + I * 0x1000ULL;
    K.BasePC = K.EntryPC;
    assert(Cache.Store(K, MakeBaseArtifact()));
    assert(Cache.HasEntryForGuestPC(K.EntryPC));
  }
  for (uint64_t I = 60ULL; I < 64ULL; ++I) {
    assert(Cache.HasEntryForGuestPC(0x200000ULL + I * 0x1000ULL));
  }
  assert(Cache.InvalidateAll() == 4U);
  assert(!Cache.HasEntryForGuestPC(0x200000ULL + 63ULL * 0x1000ULL));
}

void TestDefaultCapacityNoSelfEvictionAnd64To64() {
  static_assert(ColdFrontendReuseCache::kDefaultMaxEntries >= 512U);
  ColdFrontendReuseCache Cache;
  assert(Cache.Size() == 0U);
  assert(Cache.SlotStorageSize() == 0U);
  assert(Cache.Capacity() == ColdFrontendReuseCache::kDefaultMaxEntries);

  // Store 380 distinct entries (Alpine boot filtered-store count) and confirm
  // zero self-evictions and 100% hit rate under 32 -> 64 BudgetProof fallback.
  constexpr uint64_t kCount = 380ULL;
  for (uint64_t I = 0; I < kCount; ++I) {
    auto K = MakeBaseKey();
    K.EntryPC = 0x400000ULL + I * 0x40ULL;
    K.BasePC = K.EntryPC;
    K.RegionCodeSize = 4U;
    K.DecodedBytes = 4U;
    K.GuestBytes = {0x48, 0x89, 0xF8, 0xC3};
    K.MaxInstructions = 32U;
    K.BudgetContextSafe = true;
    K.BudgetMemoryPages = 16ULL;
    K.EnableMultiblock = false;
    K.MultiblockClosed = true;
    K.ReadOnlyMemory = true;
    K.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    auto A = MakeBaseArtifact();
    A.DecodedInstructions = 2U;
    A.DecodedBytes = 4U;
    A.ExactExceptionBoundaryPC = K.EntryPC + 3ULL;
    A.WasPostRA = true;
    A.HasTrailingPartialInsn = false;
    A.MultiblockClosed = true;
    A.ProducerMaxInstructions = 32U;
    A.Payload = {static_cast<uint8_t>(I & 0xFFU), static_cast<uint8_t>((I >> 8) & 0xFFU)};
    assert(Cache.Store(K, A));
    assert(Cache.HasEntryForGuestPC(K.EntryPC));
  }
  assert(Cache.Size() == kCount);
  assert(Cache.Stats().Evictions == 0ULL);

  for (uint64_t I = 0; I < kCount; ++I) {
    auto Q = MakeBaseKey();
    Q.EntryPC = 0x400000ULL + I * 0x40ULL;
    Q.BasePC = Q.EntryPC;
    Q.RegionCodeSize = 4U;
    Q.DecodedBytes = 4U;
    Q.GuestBytes = {0x48, 0x89, 0xF8, 0xC3};
    Q.MaxInstructions = 64U;
    Q.BudgetContextSafe = true;
    Q.BudgetMemoryPages = 16ULL;
    Q.EnableMultiblock = true;
    Q.EnableTailChaining = true;
    Q.ReadOnlyMemory = false;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    assert(Cache.TakeCommonFrontend(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Out.Payload.size() == 2U &&
           Out.Payload[0] == static_cast<uint8_t>(I & 0xFFU) &&
           Out.Payload[1] == static_cast<uint8_t>((I >> 8) & 0xFFU));
  }
  assert(Cache.Size() == 0U);
  assert(Cache.SlotStorageSize() == kCount); // Flat intrusive slots recycled with zero node heap allocs.
  assert(Cache.Stats().Hits == kCount);
  assert(!Cache.HasEntryForGuestPC(0x400000ULL));

  // Verify 64 -> 64 SingleBlockColdProbe -> SingleBlockJIT & MultiBlockJIT -> MultiBlockJIT
  // coexist cleanly alongside 32 -> 64, and PageAuthFlags / ReadOnlyMemory / HasPage2 stay strict.
  {
    auto S64 = MakeBaseKey();
    S64.EntryPC = 0x500000ULL;
    S64.BasePC = S64.EntryPC;
    S64.MaxInstructions = 64U;
    S64.EnableMultiblock = false;
    S64.ReadOnlyMemory = true;
    S64.PageAuthFlags = 0x5ULL;
    S64.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    assert(Cache.Store(S64, MakeBaseArtifact()));

    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;

    // Probe-to-probe ReadOnlyMemory drift must still reject.
    auto QProbe = S64;
    QProbe.ReadOnlyMemory = false;
    assert(!Cache.TakeCommonFrontend(QProbe, Out, R));
    assert(R == ReuseRejectReason::OptionsMismatch);

    // PageAuthFlags drift must reject.
    auto QAuth = S64;
    QAuth.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QAuth.ReadOnlyMemory = false;
    QAuth.PageAuthFlags = 0x7ULL;
    assert(!Cache.TakeCommonFrontend(QAuth, Out, R));
    assert(R == ReuseRejectReason::PageAuthMismatch);

    // HasPage2 (WantBranchPage) drift must reject.
    auto QPage2 = S64;
    QPage2.RegionKind = FrontendRegionKind::SingleBlockJIT;
    QPage2.ReadOnlyMemory = false;
    QPage2.HasPage2 = true;
    QPage2.Page2Base = 0x501000ULL;
    QPage2.Page2Size = 16U;
    assert(!Cache.TakeCommonFrontend(QPage2, Out, R));
    assert(R == ReuseRejectReason::BoundaryMismatch);

    // Valid 64 -> 64 SingleBlockColdProbe -> SingleBlockJIT hits.
    auto Q64 = S64;
    Q64.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q64.ReadOnlyMemory = false;
    assert(Cache.TakeCommonFrontend(Q64, Out, R));
    assert(R == ReuseRejectReason::None);

    // Valid 64 -> 64 MultiBlockJIT -> MultiBlockJIT hits strictly.
    auto M64 = S64;
    M64.EntryPC = 0x502000ULL;
    M64.BasePC = M64.EntryPC;
    M64.EnableMultiblock = true;
    M64.RegionKind = FrontendRegionKind::MultiBlockJIT;
    M64.ReadOnlyMemory = false;
    assert(Cache.Store(M64, MakeBaseArtifact()));
    assert(Cache.Take(M64, Out, R));
    assert(R == ReuseRejectReason::None);
  }
}

void TestOpenAddressedIndexAndBackwardShiftStress() {
  // Verify lazy zero allocation before first Store.
  ColdFrontendReuseCache Cache(1024U);
  assert(Cache.Size() == 0U);
  assert(Cache.IndexTableSize() == 0U);
  assert(Cache.SlotStorageSize() == 0U);
  assert(!Cache.HasEntryOnPage(0x400000ULL));

  // Insert 600 entries incl. duplicate EntryPC across SessionIds and RegionKinds.
  constexpr uint64_t kN = 600ULL;
  for (uint64_t I = 0; I < kN; ++I) {
    auto K = MakeBaseKey();
    K.EntryPC = 0x1000000ULL + (I % 200ULL) * 0x100ULL;
    K.BasePC = K.EntryPC + ((I & 1ULL) ? 0x10ULL : 0ULL);
    K.SessionId = 1ULL + (I / 200ULL);
    K.RegionKind = FrontendRegionKind::SingleBlockJIT;
    auto A = MakeBaseArtifact();
    A.Payload = {static_cast<uint8_t>(I & 0xFFU), static_cast<uint8_t>((I >> 8) & 0xFFU)};
    assert(Cache.Store(K, A));
    assert(Cache.HasEntryForGuestPC(K.EntryPC));
    assert(Cache.HasEntryOnPage(K.EntryPC));
  }
  assert(Cache.Size() == kN);
  assert(Cache.IndexTableSize() >= kN * 2U);
  assert((Cache.IndexTableSize() & (Cache.IndexTableSize() - 1U)) == 0U); // Power of 2.

  // Delete odd entries via Take -> heavy backward-shift delete with duplicate EntryPCs.
  for (uint64_t I = 1; I < kN; I += 2ULL) {
    auto Q = MakeBaseKey();
    Q.EntryPC = 0x1000000ULL + (I % 200ULL) * 0x100ULL;
    Q.BasePC = Q.EntryPC + 0x10ULL;
    Q.SessionId = 1ULL + (I / 200ULL);
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    assert(Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Out.Payload[0] == static_cast<uint8_t>(I & 0xFFU) &&
           Out.Payload[1] == static_cast<uint8_t>((I >> 8) & 0xFFU));
  }
  assert(Cache.Size() == kN / 2U);

  // Deleted odd entries must NOT linger; even entries must ALL still hit.
  for (uint64_t I = 0; I < kN; ++I) {
    auto Q = MakeBaseKey();
    Q.EntryPC = 0x1000000ULL + (I % 200ULL) * 0x100ULL;
    Q.BasePC = Q.EntryPC + ((I & 1ULL) ? 0x10ULL : 0ULL);
    Q.SessionId = 1ULL + (I / 200ULL);
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    if (I & 1ULL) {
      assert(!Cache.Take(Q, Out, R));
    } else {
      assert(Cache.Take(Q, Out, R));
      assert(R == ReuseRejectReason::None);
      assert(Out.Payload[0] == static_cast<uint8_t>(I & 0xFFU) &&
             Out.Payload[1] == static_cast<uint8_t>((I >> 8) & 0xFFU));
    }
  }
  assert(Cache.Size() == 0U);
  assert(!Cache.HasEntryOnPage(0x1000000ULL));

  // Heavy churn with eviction on 64-entry cache (1024 inserts, interleaved deletes).
  ColdFrontendReuseCache Small(64U);
  for (uint64_t I = 0; I < 1024ULL; ++I) {
    auto K = MakeBaseKey();
    K.EntryPC = 0x2000000ULL + I * 0x40ULL;
    K.BasePC = K.EntryPC;
    auto A = MakeBaseArtifact();
    A.Payload = {static_cast<uint8_t>(I & 0xFFU), static_cast<uint8_t>((I >> 8) & 0xFFU)};
    assert(Small.Store(K, A));
    if (I >= 16ULL && (I % 5ULL) == 0ULL) {
      auto Q = MakeBaseKey();
      Q.EntryPC = 0x2000000ULL + (I - 8ULL) * 0x40ULL;
      Q.BasePC = Q.EntryPC;
      Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
      ColdFrontendArtifact Out {};
      ReuseRejectReason R = ReuseRejectReason::CacheMiss;
      (void)Small.Take(Q, Out, R);
    }
  }
  assert(Small.Size() <= 64U);
  assert(Small.SlotStorageSize() <= 64U);
  assert(Small.InvalidateAll() == 0U || true);
  assert(Small.Size() == 0U);
}

void TestWordHashAndPageBloomSoundness() {
  // Strict-aliasing / UBSan check across all tail lengths 0..65.
  for (size_t Len : {0U, 1U, 7U, 8U, 9U, 15U, 16U, 17U, 63U, 64U, 65U}) {
    std::vector<uint8_t> B(Len);
    for (size_t I = 0; I < Len; ++I) B[I] = static_cast<uint8_t>(I * 13U + 5U);
    const uint64_t H1 = ColdFrontendReuseCache::HashGuestBytes64(B);
    const uint64_t H2 = ColdFrontendReuseCache::HashGuestBytes64(B);
    assert(H1 == H2);
    if (Len > 0U) {
      B[Len - 1U] ^= 0x01U;
      assert(ColdFrontendReuseCache::HashGuestBytes64(B) != H1);
    }
  }

  // PageBloom_ soundness: single-page, 2-page (HasPage2), and saturated >64-page span.
  ColdFrontendReuseCache Cache;
  auto K1 = MakeBaseKey();
  K1.EntryPC = 0x3000100ULL;
  K1.BasePC = 0x3000000ULL;
  K1.RegionCodeSize = 16U;
  K1.DecodedBytes = 16U;
  K1.GuestBytes.assign(16U, 0x90U);
  K1.HasPage2 = true;
  K1.Page2Base = 0x3050000ULL;
  K1.Page2Size = 32U;
  assert(Cache.Store(K1, MakeBaseArtifact()));
  assert(Cache.HasEntryOnPage(0x3000100ULL));
  assert(Cache.HasEntryOnPage(0x3050010ULL));
  assert(Cache.InvalidateByPC(0x3099000ULL) == 0U);
  assert(Cache.InvalidateByPageRange(0x3099000ULL, 4096ULL) == 0U);
  // Invalidate via Page2!
  assert(Cache.InvalidateByPC(0x3050010ULL) == 1U);
  assert(Cache.Size() == 0U);
  assert(!Cache.HasEntryOnPage(0x3000100ULL));

  // Huge span (>64 pages) saturates PageBloom cleanly (never false-negative!).
  auto KHuge = MakeBaseKey();
  KHuge.EntryPC = 0x4000000ULL;
  KHuge.BasePC = 0x4000000ULL;
  KHuge.RegionCodeSize = 80U * 4096U;
  KHuge.DecodedBytes = 80U * 4096U;
  KHuge.GuestBytes.assign(KHuge.RegionCodeSize, 0x90U);
  // Default MaxSingleEntryBytes (256 KiB) rejects 320 KiB fail-closed.
  assert(!Cache.Store(KHuge, MakeBaseArtifact()));
  Cache.SetMaxSingleEntryBytes(512U * 1024U);
  assert(Cache.Store(KHuge, MakeBaseArtifact()));
  assert(Cache.HasEntryOnPage(0x4040000ULL));
  assert(Cache.InvalidateByPC(0x404F000ULL) == 1U);
  assert(Cache.Size() == 0U);
  assert(!Cache.HasEntryOnPage(0x4040000ULL));
}

void TestZeroAllocFastPathAndKeyView() {
  static constexpr uint8_t kCode[8] = {0x48, 0x89, 0xF8, 0x48, 0x83, 0xC0, 0x01, 0xC3};
  std::vector<uint8_t> CodeVec(kCode, kCode + sizeof(kCode));
  assert(ColdFrontendReuseCache::HashGuestBytes64(kCode, sizeof(kCode)) ==
         ColdFrontendReuseCache::HashGuestBytes64(CodeVec));

  ColdFrontendReuseCache Cache;
  auto StoreK = MakeBaseKey();
  StoreK.EntryPC = 0x600000ULL;
  StoreK.BasePC = StoreK.EntryPC;
  StoreK.RegionCodeSize = sizeof(kCode);
  StoreK.DecodedBytes = sizeof(kCode);
  StoreK.GuestBytes = CodeVec;
  StoreK.MaxInstructions = 32U;
  StoreK.BudgetContextSafe = true;
  StoreK.BudgetMemoryPages = 16ULL;
  StoreK.EnableMultiblock = false;
  StoreK.MultiblockClosed = true;
  StoreK.ReadOnlyMemory = true;
  StoreK.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
  auto StoreA = MakeBaseArtifact();
  StoreA.DecodedInstructions = 3U;
  StoreA.DecodedBytes = sizeof(kCode);
  StoreA.ExactExceptionBoundaryPC = StoreK.EntryPC + sizeof(kCode);
  StoreA.WasPostRA = true;
  StoreA.MultiblockClosed = true;
  StoreA.ProducerMaxInstructions = 32U;
  StoreA.Payload = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};
  assert(Cache.Store(StoreK, StoreA));

  // Warm up one recycled slot & OutArtifact buffer.
  ColdFrontendArtifact OutArt {};
  OutArt.Payload.reserve(StoreA.Payload.size());
  ReuseRejectReason R = ReuseRejectReason::None;
  ColdFrontendReuseKeyView QV = MakeKeyView(StoreK);
  QV.RegionKind = FrontendRegionKind::MultiBlockJIT;
  QV.EnableMultiblock = true;
  QV.EnableTailChaining = true;
  QV.ReadOnlyMemory = false;
  QV.MaxInstructions = 64U;
  QV.GuestBytesPtr = kCode;
  QV.GuestBytesSize = sizeof(kCode);
  assert(Cache.LookupAndTakeView(QV, OutArt, R, true));
  assert(R == ReuseRejectReason::None);
  assert(Cache.Store(StoreK, StoreA));

  uint64_t MissAllocs = 0;
  uint64_t ViewMissAllocs = 0;
  uint64_t RecycledHitAllocs = 0;

  // 1. 10,000 MayContainEntryPC misses.
#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0;
  g_count_allocs = true;
#endif
  for (uint64_t I = 0; I < 10000ULL; ++I) {
    const uint64_t MissPC = 0x9000000ULL + I * 0x40ULL;
    volatile bool Maybe = Cache.MayContainEntryPC(MissPC);
    (void)Maybe;
  }
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  MissAllocs = g_alloc_count;
  assert(MissAllocs == 0ULL);
#endif

  // 2. 10,000 zero-copy LookupAndTakeView misses & bloom-collision rejects.
#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0;
  g_count_allocs = true;
#endif
  for (uint64_t I = 0; I < 10000ULL; ++I) {
    auto QMiss = QV;
    QMiss.EntryPC = 0xA000000ULL + I * 0x40ULL;
    QMiss.BasePC = QMiss.EntryPC;
    assert(!Cache.LookupAndTakeView(QMiss, OutArt, R, true));
  }
  // Same PC but mismatched SessionId (forces index probe & ValidateMatchView!).
  auto QBadSess = QV;
  QBadSess.SessionId = StoreK.SessionId + 99ULL;
  for (uint64_t I = 0; I < 1000ULL; ++I) {
    assert(!Cache.LookupAndTakeView(QBadSess, OutArt, R, true));
    assert(R == ReuseRejectReason::SessionMismatch);
  }
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  ViewMissAllocs = g_alloc_count;
  assert(ViewMissAllocs == 0ULL);
#endif

  // 3. 10,000 steady-state recycled Store + LookupAndTakeView cycles.
#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0;
  g_count_allocs = true;
#endif
  for (uint64_t I = 0; I < 10000ULL; ++I) {
    assert(Cache.LookupAndTakeView(QV, OutArt, R, true));
    assert(R == ReuseRejectReason::None);
    assert(Cache.Store(StoreK, StoreA));
  }
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  RecycledHitAllocs = g_alloc_count;
  assert(RecycledHitAllocs == 0ULL);
#endif

  std::cout << "[PASS] Z3 W423 ZeroAllocFastPath: miss_10k_allocs=" << MissAllocs
            << " view_miss_10k_allocs=" << ViewMissAllocs
            << " recycled_hit_10k_allocs=" << RecycledHitAllocs
#if WAFEX_TEST_HAS_ASAN
            << " (asan_mode=1)"
#endif
            << "\n";
}

void TestRepeatableCrossExecReuse() {
  static constexpr uint8_t kCode[8] = {0x48, 0x89, 0xF8, 0x48, 0x83, 0xC0, 0x05, 0xC3};
  std::vector<uint8_t> CodeVec(kCode, kCode + sizeof(kCode));
  ColdFrontendReuseCache Cache;
  auto StoreK = MakeBaseKey();
  StoreK.EntryPC = 0x700000ULL;
  StoreK.BasePC = StoreK.EntryPC;
  StoreK.RegionCodeSize = sizeof(kCode);
  StoreK.DecodedBytes = sizeof(kCode);
  StoreK.GuestBytes = CodeVec;
  StoreK.MaxInstructions = 32U;
  StoreK.BudgetContextSafe = true;
  StoreK.BudgetMemoryPages = 16ULL;
  StoreK.EnableMultiblock = false;
  StoreK.MultiblockClosed = true;
  StoreK.ReadOnlyMemory = true;
  StoreK.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
  auto StoreA = MakeBaseArtifact();
  StoreA.DecodedInstructions = 3U;
  StoreA.DecodedBytes = sizeof(kCode);
  StoreA.ExactExceptionBoundaryPC = StoreK.EntryPC + sizeof(kCode);
  StoreA.WasPostRA = true;
  StoreA.MultiblockClosed = true;
  StoreA.ProducerMaxInstructions = 32U;
  StoreA.Payload = {0x11U, 0x22U, 0x33U, 0x44U};
  assert(Cache.Store(StoreK, StoreA));
  assert(Cache.Size() == 1U);

  auto QV = MakeKeyView(StoreK);
  QV.RegionKind = FrontendRegionKind::MultiBlockJIT;
  QV.EnableMultiblock = true;
  QV.EnableTailChaining = true;
  QV.ReadOnlyMemory = false;
  QV.MaxInstructions = 64U;
  ColdFrontendArtifact OutArt {};
  OutArt.Payload.reserve(StoreA.Payload.size());
  ReuseRejectReason R = ReuseRejectReason::CacheMiss;

  // Peek must NOT increment Hits.
  assert(Cache.PeekReusableView(QV, OutArt, R, true));
  assert(R == ReuseRejectReason::None && Cache.Stats().Hits == 0U && Cache.Size() == 1U);

  // 4 consecutive repeatable hits (exec 1..4) with 0 heap allocs & 0 evictions.
#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0;
  g_count_allocs = true;
#endif
  for (int Exec = 0; Exec < 4; ++Exec) {
    const ColdFrontendArtifact* Dir = Cache.LookupReusableDirect(QV, R, true);
    assert(Dir != nullptr && R == ReuseRejectReason::None && Dir->Payload == StoreA.Payload);
    assert(Cache.LookupReusableView(QV, OutArt, R, true));
    assert(R == ReuseRejectReason::None && OutArt.Payload == StoreA.Payload);
  }
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  assert(g_alloc_count == 0ULL);
#endif
  assert(Cache.Size() == 1U);
  assert(Cache.Stats().Hits == 8U);
  assert(Cache.Stats().Evictions == 0U);

  // Strict invalidation guards: tampered byte, epoch bump, page-range invalidate.
  uint8_t BadCode[8];
  for (size_t I = 0; I < 8U; ++I) BadCode[I] = kCode[I];
  BadCode[7] ^= 0x01U;
  auto QBad = QV; QBad.GuestBytesPtr = BadCode;
  assert(Cache.LookupReusableDirect(QBad, R, true) == nullptr && R == ReuseRejectReason::BytesMismatch);
  auto QEpoch = QV; QEpoch.CodePageEpoch += 1ULL;
  assert(Cache.LookupReusableDirect(QEpoch, R, true) == nullptr && R == ReuseRejectReason::EpochMismatch);
  assert(Cache.InvalidateByPageRange(StoreK.BasePC & ~4095ULL, 4096ULL) == 1U);
  assert(Cache.Size() == 0U);
  assert(Cache.LookupReusableDirect(QV, R, true) == nullptr && R == ReuseRejectReason::CacheMiss);

  // Page2Bytes well-formedness guards on ColdFrontendReuseKeyView.
  ColdFrontendReuseKeyView BadNoP2 = QV;
  BadNoP2.HasPage2 = false; BadNoP2.Page2BytesSize = 4U; BadNoP2.Page2BytesPtr = kCode;
  assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(BadNoP2));
  ColdFrontendReuseKeyView BadP2Mismatch = QV;
  BadP2Mismatch.HasPage2 = true; BadP2Mismatch.Page2Base = 0x701000ULL;
  BadP2Mismatch.Page2Size = 8U; BadP2Mismatch.Page2BytesSize = 4U; BadP2Mismatch.Page2BytesPtr = kCode;
  assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(BadP2Mismatch));
  ColdFrontendReuseKeyView BadP2Null = BadP2Mismatch;
  BadP2Null.Page2BytesSize = 8U; BadP2Null.Page2BytesPtr = nullptr;
  assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(BadP2Null));

  std::cout << "[PASS] Z3 W425 RepeatableReuseCache: hits=8 size_kept=1 tamper_reject=1 epoch_reject=1 inval_miss=1\n";
}

void TestByteBudgetAndAntiThrash4xReplay() {
  static_assert(ColdFrontendReuseCache::kDefaultMaxEntries >= 2048U);
  static_assert(ColdFrontendReuseCache::kDefaultMaxTotalBytes == 16U * 1024U * 1024U);
  static_assert(ColdFrontendReuseCache::kDefaultMaxSingleEntryBytes == 256U * 1024U);

  // Lazy empty state: 0 B heap, 0 slots, 0 index entries.
  {
    ColdFrontendReuseCache Empty;
    assert(Empty.Size() == 0U);
    assert(Empty.SlotStorageSize() == 0U);
    assert(Empty.IndexTableSize() == 0U);
    assert(Empty.TotalStorageBytes() == 0U);
    assert(Empty.Capacity() == 2048U);
    assert(Empty.MaxTotalBytes() == 16U * 1024U * 1024U);
    assert(Empty.MaxSingleEntryBytes() == 256U * 1024U);
  }

  // ProvenPage1SpanBytes / ProvenPage2SpanBytes well-formedness guards.
  {
    static constexpr uint8_t kB[8] = {0x48, 0x89, 0xF8, 0xC3, 0x90, 0x90, 0x90, 0x90};
    ColdFrontendReuseKeyView V {};
    V.RegionCodeSize = 8U; V.DecodedBytes = 8U;
    V.GuestBytesPtr = kB; V.GuestBytesSize = 8U;
    V.ProvenPage1SpanBytes = 4U;
    assert(ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage1SpanBytes = 9U; // > GuestBytesSize -> fail closed.
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage1SpanBytes = 4U;
    V.HasPage2 = false; V.ProvenPage2SpanBytes = 1U;
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.HasPage2 = true; V.Page2Base = 0x801000ULL; V.Page2Size = 8U;
    V.Page2BytesPtr = kB; V.Page2BytesSize = 8U;
    V.ProvenPage2SpanBytes = 4U;
    assert(ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage2SpanBytes = 9U;
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));

    // W428: explicit (Offset, Span) sub-range bounds checks.
    V.ProvenPage1Offset = 2U; V.ProvenPage1SpanBytes = 0U; // Offset without Span -> fail closed.
    V.ProvenPage2Offset = 0U; V.ProvenPage2SpanBytes = 0U;
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage1Offset = 2U; V.ProvenPage1SpanBytes = 6U; // 2 + 6 == 8 -> valid.
    assert(ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage1Offset = 3U; V.ProvenPage1SpanBytes = 6U; // 3 + 6 == 9 > 8 -> fail closed.
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage1Offset = 0U; V.ProvenPage1SpanBytes = 0U;
    V.ProvenPage2Offset = 5U; V.ProvenPage2SpanBytes = 3U; // 5 + 3 == 8 -> valid.
    assert(ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage2Offset = 5U; V.ProvenPage2SpanBytes = 4U; // 5 + 4 == 9 > 8 -> fail closed.
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.ProvenPage2Offset = 2U; V.ProvenPage2SpanBytes = 0U;
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));
    V.HasPage2 = false; V.Page2Base = 0ULL; V.Page2Size = 0U;
    V.Page2BytesPtr = nullptr; V.Page2BytesSize = 0U;
    V.ProvenPage2Offset = 1U; V.ProvenPage2SpanBytes = 0U;
    assert(!ColdFrontendReuseCache::IsKeyViewWellFormed(V));

    // W428: ValidateMatchViewWithBytes sub-range [2, 6) matching.
    auto SK = MakeBaseKey();
    SK.RegionCodeSize = 8U; SK.DecodedBytes = 8U;
    SK.GuestBytes.assign(kB, kB + 8U);
    uint8_t QueryBuf[8];
    for (size_t I = 0; I < 8U; ++I) QueryBuf[I] = kB[I];
    auto QV = MakeKeyView(SK); QV.GuestBytesPtr = QueryBuf; QV.GuestBytesSize = 8U;
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SK, kB + 2, 4U, QV, false, nullptr, 0ULL, 0ULL, true, 2U) ==
           ReuseRejectReason::None);
    QueryBuf[0] ^= 0xFFU; QueryBuf[7] ^= 0xFFU; // Outside [2, 6) -> ignored.
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SK, kB + 2, 4U, QV, false, nullptr, 0ULL, 0ULL, true, 2U) ==
           ReuseRejectReason::None);
    QueryBuf[2] ^= 0x01U; // First byte inside [2, 6) -> BytesMismatch.
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SK, kB + 2, 4U, QV, false, nullptr, 0ULL, 0ULL, true, 2U) ==
           ReuseRejectReason::BytesMismatch);
    QueryBuf[2] ^= 0x01U;
    QueryBuf[5] ^= 0x01U; // Last byte inside [2, 6) -> BytesMismatch.
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SK, kB + 2, 4U, QV, false, nullptr, 0ULL, 0ULL, true, 2U) ==
           ReuseRejectReason::BytesMismatch);
    QueryBuf[5] ^= 0x01U;
    QV.GuestBytesSize = 5U; // Too short for [2, 6) -> BoundaryMismatch under PC-anchored containment.
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SK, kB + 2, 4U, QV, false, nullptr, 0ULL, 0ULL, true, 2U) ==
           ReuseRejectReason::BoundaryMismatch);
    std::cout << "[PASS] Z3 W428 SpanOffsetBoundsCache: well_formed=1 subrange_match=1 outer_ignored=1 inner_tamper_reject=1 short_reject=1\n";
  }

  // Byte-budget eviction + oversized fail-closed guard (no existing entry wiped).
  {
    ColdFrontendReuseCache Budget(100U, 1000U);
    Budget.SetMaxSingleEntryBytes(400U);
    for (uint64_t I = 0; I < 4ULL; ++I) {
      auto K = MakeBaseKey();
      K.EntryPC = 0x900000ULL + I * 0x100ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = 100U;
      K.DecodedBytes = 100U;
      K.GuestBytes.assign(100U, static_cast<uint8_t>(I + 1U));
      auto A = MakeBaseArtifact();
      A.Payload.assign(200U, static_cast<uint8_t>(I + 0x10U)); // Total entry = 300 B.
      assert(Budget.Store(K, A));
      assert(Budget.TotalStorageBytes() <= 1000U);
    }
    assert(Budget.Size() == 3U);
    assert(Budget.TotalStorageBytes() == 900U);
    assert(Budget.Stats().ByteBudgetEvictions == 1ULL);
    assert(Budget.Stats().Evictions == 1ULL);

    // Oversized entry (> MaxSingleEntryBytes=400) must reject with 0 evictions!
    auto HugeK = MakeBaseKey();
    HugeK.EntryPC = 0x910000ULL;
    HugeK.BasePC = HugeK.EntryPC;
    HugeK.RegionCodeSize = 100U;
    HugeK.DecodedBytes = 100U;
    HugeK.GuestBytes.assign(100U, 0xAAU);
    auto HugeA = MakeBaseArtifact();
    HugeA.Payload.assign(400U, 0xBBU); // Total 500 B > 400 B.
    assert(!Budget.Store(HugeK, HugeA));
    assert(Budget.Size() == 3U);
    assert(Budget.TotalStorageBytes() == 900U);
    assert(Budget.Stats().ByteBudgetEvictions == 1ULL);

    // Entry 0 evicted; entries 1..3 remain exact hits.
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    auto Q0 = MakeBaseKey();
    Q0.EntryPC = 0x900000ULL; Q0.BasePC = Q0.EntryPC;
    Q0.RegionCodeSize = 100U; Q0.DecodedBytes = 100U;
    Q0.GuestBytes.assign(100U, 1U);
    Q0.RegionKind = FrontendRegionKind::SingleBlockJIT;
    assert(!Budget.Take(Q0, Out, R) && R == ReuseRejectReason::CacheMiss);
    for (uint64_t I = 1; I < 4ULL; ++I) {
      auto Q = MakeBaseKey();
      Q.EntryPC = 0x900000ULL + I * 0x100ULL; Q.BasePC = Q.EntryPC;
      Q.RegionCodeSize = 100U; Q.DecodedBytes = 100U;
      Q.GuestBytes.assign(100U, static_cast<uint8_t>(I + 1U));
      Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
      assert(Budget.Take(Q, Out, R) && R == ReuseRejectReason::None);
    }
    assert(Budget.Size() == 0U && Budget.TotalStorageBytes() == 0U);
  }

  // Replace shrinking/growing with byte-budget eviction of another LRU entry.
  {
    ColdFrontendReuseCache Rep(10U, 700U);
    auto K0 = MakeBaseKey(); K0.EntryPC = 0x920000ULL; K0.BasePC = K0.EntryPC;
    K0.RegionCodeSize = 100U; K0.DecodedBytes = 100U; K0.GuestBytes.assign(100U, 1U);
    auto A0 = MakeBaseArtifact(); A0.Payload.assign(200U, 1U); // 300 B
    auto K1 = K0; K1.EntryPC = 0x920100ULL; K1.BasePC = K1.EntryPC; K1.GuestBytes.assign(100U, 2U);
    auto A1 = MakeBaseArtifact(); A1.Payload.assign(200U, 2U); // 300 B
    assert(Rep.Store(K0, A0));
    assert(Rep.Store(K1, A1));
    assert(Rep.TotalStorageBytes() == 600U);
    // Replace K1 with 500 B -> must evict K0 (300 B) so Total = 500 <= 700.
    A1.Payload.assign(400U, 3U); // 500 B
    assert(Rep.Store(K1, A1));
    assert(Rep.Size() == 1U && Rep.TotalStorageBytes() == 500U);
    assert(Rep.Stats().ByteBudgetEvictions == 1ULL);
    assert(Rep.InvalidateAll() == 1U && Rep.TotalStorageBytes() == 0U);
  }

  // 600 distinct MultiBlockJIT entries x 4 repeated execs (exec 1 stores 600,
  // exec 2/3/4 = 1800/1800 hits, 0 evictions, 0 steady-state allocs, bounded bytes).
  {
    ColdFrontendReuseCache Replay;
    constexpr uint64_t kEntries = 600ULL;
    constexpr size_t kCodeLen = 16U;
    std::vector<std::array<uint8_t, kCodeLen>> Codes(kEntries);
    const auto BaseK = MakeBaseKey();
    auto MakeMbKey = [&](uint64_t I) {
      ColdFrontendReuseKeyView V = MakeKeyView(BaseK);
      V.EntryPC = 0x4000000ULL + I * 0x100ULL;
      V.BasePC = V.EntryPC;
      V.RegionCodeSize = kCodeLen;
      V.DecodedBytes = kCodeLen;
      V.GuestBytesPtr = Codes[I].data();
      V.GuestBytesSize = kCodeLen;
      V.MaxInstructions = 64U;
      V.BudgetContextSafe = true;
      V.BudgetMemoryPages = 16ULL;
      V.EnableMultiblock = true;
      V.EnableTailChaining = true;
      V.RegionKind = FrontendRegionKind::MultiBlockJIT;
      V.CodePageEpoch = 1ULL;
      V.PageAuthFlags = 0x5ULL;
      V.SessionId = 42ULL;
      return V;
    };
    for (uint64_t I = 0; I < kEntries; ++I) {
      for (size_t J = 0; J < kCodeLen; ++J) {
        Codes[I][J] = static_cast<uint8_t>((I + J * 7U) & 0xFFU);
      }
      auto K = MakeBaseKey();
      K.EntryPC = 0x4000000ULL + I * 0x100ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = kCodeLen;
      K.DecodedBytes = kCodeLen;
      K.GuestBytes.assign(Codes[I].begin(), Codes[I].end());
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.EnableTailChaining = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 1ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 42ULL;
      auto A = MakeBaseArtifact();
      A.Payload.assign(128U, static_cast<uint8_t>(I & 0xFFU));
      assert(Replay.Store(K, A));
    }
    assert(Replay.Size() == kEntries);
    assert(Replay.Stats().Evictions == 0ULL);
    assert(Replay.Stats().ByteBudgetEvictions == 0ULL);
    assert(Replay.TotalStorageBytes() == kEntries * (kCodeLen + 128U));
    assert(Replay.TotalStorageBytes() <= Replay.MaxTotalBytes());

#if !WAFEX_TEST_HAS_ASAN
    g_alloc_count = 0ULL;
    g_count_allocs = true;
#endif
    uint64_t Hits = 0;
    for (int Exec = 2; Exec <= 4; ++Exec) {
      for (uint64_t I = 0; I < kEntries; ++I) {
        const auto Q = MakeMbKey(I);
        ReuseRejectReason R = ReuseRejectReason::CacheMiss;
        const auto* Dir = Replay.LookupReusableDirect(Q, R, false);
        assert(Dir != nullptr && R == ReuseRejectReason::None &&
               Dir->Payload.size() == 128U &&
               Dir->Payload[0] == static_cast<uint8_t>(I & 0xFFU));
        ++Hits;
      }
    }
#if !WAFEX_TEST_HAS_ASAN
    g_count_allocs = false;
    assert(g_alloc_count == 0ULL);
#endif
    assert(Hits == 1800ULL && Replay.Stats().Hits == 1800ULL);
    assert(Replay.Stats().Evictions == 0ULL && Replay.Size() == kEntries);
    std::cout << "[PASS] Z3 W427 Replay600x4Cache: entries=600 hits=" << Hits
              << " evictions=0 steady_allocs=0 bytes=" << Replay.TotalStorageBytes()
              << " max_bytes=" << Replay.MaxTotalBytes() << "\n";
  }
}

void TestSameEntryPCMultiKeyCoexistence() {
  static constexpr uint8_t kCode[8] = {0x48, 0x89, 0xF8, 0x48, 0x83, 0xC0, 0x01, 0xC3};
  static constexpr uint8_t kP2[16] = {
    0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
  };
  constexpr uint64_t kPC = 0xA00000ULL;
  constexpr uint64_t kP2Base = 0xA01000ULL;

  ColdFrontendReuseCache Cache;
  auto KProbe = MakeBaseKey();
  KProbe.EntryPC = kPC; KProbe.BasePC = kPC;
  KProbe.RegionCodeSize = 8U; KProbe.DecodedBytes = 8U;
  KProbe.GuestBytes.assign(kCode, kCode + 8U);
  KProbe.MaxInstructions = 32U;
  KProbe.BudgetContextSafe = true; KProbe.BudgetMemoryPages = 16ULL;
  KProbe.EnableMultiblock = false; KProbe.MultiblockClosed = true;
  KProbe.ReadOnlyMemory = true;
  KProbe.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
  KProbe.CodePageEpoch = 10ULL; KProbe.PageAuthFlags = 0x5ULL; KProbe.SessionId = 55ULL;
  auto AProbe = MakeBaseArtifact();
  AProbe.DecodedInstructions = 3U; AProbe.DecodedBytes = 8U;
  AProbe.ExactExceptionBoundaryPC = kPC + 7ULL;
  AProbe.WasPostRA = true; AProbe.MultiblockClosed = true;
  AProbe.ProducerMaxInstructions = 32U;
  AProbe.Payload = {0x11U};

  auto KMb = KProbe;
  KMb.MaxInstructions = 64U; KMb.EnableMultiblock = true; KMb.MultiblockClosed = false;
  KMb.ReadOnlyMemory = false; KMb.RegionKind = FrontendRegionKind::MultiBlockJIT;
  auto AMb = MakeBaseArtifact(); AMb.Payload = {0x22U};

  auto KMbP2 = KMb;
  KMbP2.HasPage2 = true; KMbP2.Page2Base = kP2Base; KMbP2.Page2Size = sizeof(kP2);
  auto AMbP2 = MakeBaseArtifact(); AMbP2.Payload = {0x33U};

  auto KMbEpoch = KMb;
  KMbEpoch.CodePageEpoch = 99ULL;
  auto AMbEpoch = MakeBaseArtifact(); AMbEpoch.Payload = {0x44U};

  assert(Cache.Store(KProbe, AProbe));
  assert(Cache.Store(KMb, AMb));
  assert(Cache.Store(KMbP2, AMbP2));
  assert(Cache.Store(KMbEpoch, AMbEpoch));
  assert(Cache.Size() == 4U);

  auto VProbe = MakeKeyView(KProbe);
  auto VMb = MakeKeyView(KMb);
  auto VMbP2 = MakeKeyView(KMbP2); VMbP2.Page2BytesPtr = kP2; VMbP2.Page2BytesSize = sizeof(kP2);
  auto VMbEpoch = MakeKeyView(KMbEpoch);

#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0ULL;
  g_count_allocs = true;
#endif
  for (int Round = 0; Round < 4; ++Round) {
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    const auto* P0 = Cache.LookupReusableDirect(VProbe, R, false);
    assert(P0 && R == ReuseRejectReason::None && P0->Payload.size() == 1U && P0->Payload[0] == 0x11U);
    const auto* P1 = Cache.LookupReusableDirect(VMb, R, false);
    assert(P1 && R == ReuseRejectReason::None && P1->Payload.size() == 1U && P1->Payload[0] == 0x22U);
    const auto* P2 = Cache.LookupReusableDirect(VMbP2, R, false);
    assert(P2 && R == ReuseRejectReason::None && P2->Payload.size() == 1U && P2->Payload[0] == 0x33U);
    const auto* P3 = Cache.LookupReusableDirect(VMbEpoch, R, false);
    assert(P3 && R == ReuseRejectReason::None && P3->Payload.size() == 1U && P3->Payload[0] == 0x44U);
  }
  // Common-frontend query for MultiBlockJIT must prefer exact MultiBlockJIT (0x22)
  // over cross-mode SingleBlockColdProbe (0x11) sharing the same EntryPC bucket.
  {
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    const auto* Pref = Cache.LookupReusableDirect(VMb, R, true);
    assert(Pref && R == ReuseRejectReason::None && Pref->Payload.size() == 1U && Pref->Payload[0] == 0x22U);
  }
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  assert(g_alloc_count == 0ULL);
#endif

  // InvalidateByPageRange(Page2Base) must evict ONLY the HasPage2=true entry.
  assert(Cache.InvalidateByPageRange(kP2Base, 4096ULL) == 1U);
  assert(Cache.Size() == 3U);
  // InvalidateByPC(kPC) must evict the remaining 3 entries.
  assert(Cache.InvalidateByPC(kPC) == 3U);
  assert(Cache.Size() == 0U);
  std::cout << "[PASS] Z3 W429 SameEntryPCCoexistenceCache: keys=4 hits=16 steady_allocs=0 exact_pref=1 p2_only_inval=1 pc_inval=3\n";
}

void TestPcAnchoredSpanContainmentAndFastLookup() {
  constexpr uint64_t kPageBase = 0xB00000ULL;
  constexpr uint64_t kEntryPC = 0xB00080ULL;
  constexpr size_t kSpanLen = 16U;
  std::vector<uint8_t> Page4K(4096U, 0x90U);
  for (size_t I = 0; I < kSpanLen; ++I) {
    Page4K[0x80U + I] = static_cast<uint8_t>(0x30U + I);
  }

  // Direction 1: Stored with BasePC==EntryPC (0xB00080, size=0xF80, span=[0, 16)),
  // queried with BasePC==PageBase (0xB00000, size=4096).
  auto SEntry = MakeBaseKey();
  SEntry.EntryPC = kEntryPC; SEntry.BasePC = kEntryPC;
  SEntry.RegionCodeSize = 0xF80U; SEntry.DecodedBytes = 0xF80U;
  SEntry.GuestBytes.assign(Page4K.begin() + 0x80, Page4K.end());

  auto QPage = MakeKeyView(SEntry);
  QPage.BasePC = kPageBase; QPage.RegionCodeSize = 4096U; QPage.DecodedBytes = 4096U;
  QPage.GuestBytesPtr = Page4K.data(); QPage.GuestBytesSize = 4096U;

  // Positive match across BasePC==EntryPC -> BasePC==PageBase.
  assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
             SEntry, Page4K.data() + 0x80, kSpanLen, QPage, false, nullptr, 0ULL, 0ULL, true, 0U) ==
         ReuseRejectReason::None);
  // Untouched prefix/tail outside [0xB00080, 0xB00090) safely ignored.
  Page4K[0x00U] ^= 0xFFU; Page4K[0x200U] ^= 0xFFU;
  assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
             SEntry, Page4K.data() + 0x80, kSpanLen, QPage, false, nullptr, 0ULL, 0ULL, true, 0U) ==
         ReuseRejectReason::None);
  Page4K[0x00U] ^= 0xFFU; Page4K[0x200U] ^= 0xFFU;

  // Direction 2: Stored with BasePC==PageBase (0xB00000, size=4096, span=[0x80, 0x90)),
  // queried with BasePC==EntryPC (0xB00080, size=0xF80).
  auto SPage = SEntry;
  SPage.BasePC = kPageBase; SPage.RegionCodeSize = 4096U; SPage.DecodedBytes = 4096U;
  SPage.GuestBytes = Page4K;
  auto QEntry = MakeKeyView(SEntry);
  QEntry.GuestBytesPtr = Page4K.data() + 0x80; QEntry.GuestBytesSize = 0xF80U;
  assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
             SPage, Page4K.data() + 0x80, kSpanLen, QEntry, false, nullptr, 0ULL, 0ULL, true, 0x80U) ==
         ReuseRejectReason::None);

  // Negatives: starts after, ends before, different 4 KiB page, 1-byte tamper, legacy non-sliced.
  {
    auto QAfter = QPage; QAfter.BasePC = kEntryPC + 1ULL; QAfter.RegionCodeSize = 0xF7FU;
    QAfter.GuestBytesPtr = Page4K.data() + 0x81; QAfter.GuestBytesSize = 0xF7FU;
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SEntry, Page4K.data() + 0x80, kSpanLen, QAfter, false, nullptr, 0ULL, 0ULL, true, 0U) ==
           ReuseRejectReason::BoundaryMismatch);

    auto QShort = QPage; QShort.RegionCodeSize = 0x8FU; QShort.GuestBytesSize = 0x8FU;
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SEntry, Page4K.data() + 0x80, kSpanLen, QShort, false, nullptr, 0ULL, 0ULL, true, 0U) ==
           ReuseRejectReason::BoundaryMismatch);

    auto QDiffPg = QPage; QDiffPg.BasePC = kPageBase + 0x1000ULL;
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SEntry, Page4K.data() + 0x80, kSpanLen, QDiffPg, false, nullptr, 0ULL, 0ULL, true, 0U) ==
           ReuseRejectReason::BoundaryMismatch);

    std::vector<uint8_t> Bad = Page4K;
    Bad[0x80U + kSpanLen - 1U] ^= 0x01U;
    auto QBad = QPage; QBad.GuestBytesPtr = Bad.data();
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SEntry, Page4K.data() + 0x80, kSpanLen, QBad, false, nullptr, 0ULL, 0ULL, true, 0U) ==
           ReuseRejectReason::BytesMismatch);

    // Legacy non-sliced (AllowSpanPrefix=false) keeps strict BasePC equality.
    assert(ColdFrontendReuseCache::ValidateMatchViewWithBytes(
               SEntry, SEntry.GuestBytes.data(), SEntry.GuestBytes.size(), QPage, false, nullptr, 0ULL, 0ULL, false, 0U) ==
           ReuseRejectReason::BoundaryMismatch);
  }

  // Zero-full-page-hash fast-path timing & 0-alloc proof (1000 hits).
  const std::vector<uint8_t> StoredSpan(Page4K.begin() + 0x80, Page4K.begin() + 0x80 + kSpanLen);
#if !WAFEX_TEST_HAS_ASAN
  g_alloc_count = 0ULL;
  g_count_allocs = true;
#endif
  const auto T0 = std::chrono::steady_clock::now();
  for (int I = 0; I < 1000; ++I) {
    const auto R = ColdFrontendReuseCache::ValidateMatchViewWithBytes(
        SEntry, StoredSpan.data(), kSpanLen, QPage, false, nullptr, 0ULL, 0ULL, true, 0U);
    assert(R == ReuseRejectReason::None);
  }
  const double Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - T0).count() / 1000.0;
#if !WAFEX_TEST_HAS_ASAN
  g_count_allocs = false;
  assert(g_alloc_count == 0ULL);
#endif
  std::cout << "[PASS] Z3 W430 PcAnchoredContainmentCache: bidir=1 neg_bounds=3 tamper_reject=1 outer_ignored=1 legacy_strict=1 allocs=0 ns="
            << Ns << "\n";
}

void TestScanResistantSecondChanceEviction() {
  constexpr uint64_t kRep = 513ULL;
  constexpr uint64_t kFlood = 2500ULL;
  constexpr size_t kCodeLen = 8U;
  static constexpr uint8_t kCode[kCodeLen] = {0x48, 0x89, 0xF8, 0x48, 0x83, 0xC0, 0x01, 0xC3};

  auto RunFlood = [&](bool HitOnce) -> std::pair<uint64_t, uint64_t> {
    ColdFrontendReuseCache Cache; // Default 2048 entries, 16 MiB cap.
    for (uint64_t I = 0; I < kRep; ++I) {
      auto K = MakeBaseKey();
      K.EntryPC = 0xC000000ULL + I * 0x40ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = kCodeLen;
      K.DecodedBytes = kCodeLen;
      K.GuestBytes.assign(kCode, kCode + kCodeLen);
      K.MaxInstructions = 64U;
      K.EnableMultiblock = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      auto A = MakeBaseArtifact();
      A.Payload = {static_cast<uint8_t>(I & 0xFFU), static_cast<uint8_t>((I >> 8) & 0xFFU)};
      assert(Cache.Store(K, A));
    }
    if (HitOnce) {
      const auto BaseK = MakeBaseKey();
      for (uint64_t I = 0; I < kRep; ++I) {
        auto Q = MakeKeyView(BaseK);
        Q.EntryPC = 0xC000000ULL + I * 0x40ULL;
        Q.BasePC = Q.EntryPC;
        Q.RegionCodeSize = kCodeLen;
        Q.DecodedBytes = kCodeLen;
        Q.GuestBytesPtr = kCode;
        Q.GuestBytesSize = kCodeLen;
        Q.MaxInstructions = 64U;
        Q.EnableMultiblock = true;
        Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
        ReuseRejectReason R = ReuseRejectReason::CacheMiss;
        assert(Cache.LookupReusableDirect(Q, R, false) != nullptr && R == ReuseRejectReason::None);
      }
    }
    // Flood with 2,500 one-shot blocks (> 2048 cache capacity).
    for (uint64_t I = 0; I < kFlood; ++I) {
      auto K = MakeBaseKey();
      K.EntryPC = 0xD000000ULL + I * 0x40ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = kCodeLen;
      K.DecodedBytes = kCodeLen;
      K.GuestBytes.assign(kCode, kCode + kCodeLen);
      K.MaxInstructions = 64U;
      K.EnableMultiblock = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      auto A = MakeBaseArtifact();
      A.Payload = {0xEEU};
      assert(Cache.Store(K, A));
    }
    assert(Cache.Size() == 2048U);
    uint64_t Survived = 0;
    const auto BaseK = MakeBaseKey();
#if !WAFEX_TEST_HAS_ASAN
    if (HitOnce) {
      g_alloc_count = 0ULL;
      g_count_allocs = true;
    }
#endif
    for (uint64_t I = 0; I < kRep; ++I) {
      auto Q = MakeKeyView(BaseK);
      Q.EntryPC = 0xC000000ULL + I * 0x40ULL;
      Q.BasePC = Q.EntryPC;
      Q.RegionCodeSize = kCodeLen;
      Q.DecodedBytes = kCodeLen;
      Q.GuestBytesPtr = kCode;
      Q.GuestBytesSize = kCodeLen;
      Q.MaxInstructions = 64U;
      Q.EnableMultiblock = true;
      Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
      ReuseRejectReason R = ReuseRejectReason::CacheMiss;
      if (Cache.LookupReusableDirect(Q, R, false) != nullptr && R == ReuseRejectReason::None) {
        ++Survived;
      }
    }
#if !WAFEX_TEST_HAS_ASAN
    if (HitOnce) {
      g_count_allocs = false;
      assert(g_alloc_count == 0ULL);
    }
#endif
    return {Survived, Cache.Stats().SecondChancePromotions};
  };

  const auto [PlainSurvived, PlainPromos] = RunFlood(false);
  const auto [ScSurvived, ScPromos] = RunFlood(true);
  // Plain LRU (ReuseToken==0) loses ALL 513 blocks to a 2500-entry scan flood.
  assert(PlainSurvived == 0ULL && PlainPromos == 0ULL);
  // Second-chance (kMaxEvictScan=4) saves ~80% of the 513 repeating blocks in O(1)!
  assert(ScSurvived >= 400ULL && ScPromos > 0ULL);
  std::cout << "[PASS] Z3 W431 ScanResistanceCache: plain_lru=" << PlainSurvived << "/513"
            << " second_chance=" << ScSurvived << "/513 promos=" << ScPromos
            << " steady_allocs=0\n";
}

void TestLruEvictionAndStress() {
  ColdFrontendReuseCache Cache(4U);
  for (uint64_t I = 0; I < 64ULL; ++I) {
    auto K = MakeBaseKey();
    K.EntryPC = 0x100000ULL + I * 0x1000ULL;
    K.BasePC = K.EntryPC;
    auto A = MakeBaseArtifact();
    A.Payload = {static_cast<uint8_t>(I)};
    assert(Cache.Store(K, A));
    assert(Cache.Size() <= 4U);
  }
  assert(Cache.Size() == 4U);
  assert(Cache.SlotStorageSize() == 4U); // Bounded flat intrusive LRU never grows past capacity.
  assert(Cache.Stats().Evictions == 60ULL);

  // Oldest (I=0) must be evicted; newest (I=60..63) must remain.
  for (uint64_t I : {0ULL, 59ULL}) {
    auto Q = MakeBaseKey();
    Q.EntryPC = 0x100000ULL + I * 0x1000ULL;
    Q.BasePC = Q.EntryPC;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::None;
    assert(!Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::CacheMiss);
  }
  for (uint64_t I = 60ULL; I < 64ULL; ++I) {
    auto Q = MakeBaseKey();
    Q.EntryPC = 0x100000ULL + I * 0x1000ULL;
    Q.BasePC = Q.EntryPC;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    ColdFrontendArtifact Out {};
    ReuseRejectReason R = ReuseRejectReason::CacheMiss;
    assert(Cache.Take(Q, Out, R));
    assert(R == ReuseRejectReason::None);
    assert(Out.Payload == std::vector<uint8_t>({static_cast<uint8_t>(I)}));
  }
  assert(Cache.Size() == 0U);
}

} // namespace

int main() {
  TestPositiveOneShotFallback();
  TestAntiMasqueradeMultiblock();
  TestCommonFrontendCrossModeReuse();
  TestMaxInstructionsEquivalence();
  TestPcBloomNoFalseNegatives();
  TestDefaultCapacityNoSelfEvictionAnd64To64();
  TestOpenAddressedIndexAndBackwardShiftStress();
  TestWordHashAndPageBloomSoundness();
  TestZeroAllocFastPathAndKeyView();
  TestRepeatableCrossExecReuse();
  TestByteBudgetAndAntiThrash4xReplay();
  TestSameEntryPCMultiKeyCoexistence();
  TestPcAnchoredSpanContainmentAndFastLookup();
  TestScanResistantSecondChanceEviction();
  TestByteTamper();
  TestBoundaryAndOptionMismatches();
  TestAuthEpochSessionAndInvalidation();
  TestLruEvictionAndStress();
  std::cout << "COLD_FRONTEND_REUSE_CACHE_OK\n";
  return 0;
}
