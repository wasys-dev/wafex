// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Wafex::GuestIR {

enum class FrontendRegionKind : uint8_t {
  SingleBlockColdProbe = 0,
  SingleBlockJIT = 1,
  MultiBlockJIT = 2,
};

enum class ReuseRejectReason : uint8_t {
  None = 0,
  CacheMiss = 1,
  SessionMismatch = 2,
  ArchMismatch = 3,
  MultiblockMismatch = 4,
  BoundaryMismatch = 5,
  OptionsMismatch = 6,
  PageAuthMismatch = 7,
  EpochMismatch = 8,
  BytesMismatch = 9,
};

// Complete exact-match key for reusing a verified frontend decode/IR result
// when a cold probe declines and immediately falls back to JIT.
// All fields and GuestBytes are compared directly (never hash-only).
struct ColdFrontendReuseKey {
  uint8_t GuestArch {0};
  uint64_t EntryPC {0};
  uint64_t BasePC {0};

  // Region boundaries (including optional second code page).
  uint32_t RegionCodeSize {0};
  uint32_t DecodedBytes {0};
  bool HasPage2 {false};
  uint64_t Page2Base {0};
  uint32_t Page2Size {0};

  // Exact guest code bytes verified byte-for-byte.
  std::vector<uint8_t> GuestBytes {};

  // Compile options affecting frontend decoding / IR semantics.
  uint32_t MaxInstructions {0};
  // Opt-in SnapshotLimit isolation downgrade marker (Z3 W443): non-zero ONLY
  // when SnapshotLimit lowered an entry from SnapshotLimitDowngradedFrom (e.g.
  // 64) down to MaxInstructions (e.g. 1) for ind_call_rip_got / RMW / split-store.
  // Explicit single-step entries MUST leave this 0 so they never match Max=64.
  uint32_t SnapshotLimitDowngradedFrom {0};
  // Set true only after verifying Arch==X86_64 and all unkeyed frontend
  // inputs (!IsThumb, no LiveSpecGPRs, !Compat32, !HasTrapFlag,
  // !BLOCK_DEBUGGING, !SingleStepConfig, !GdbServer, !RFLAG_TF_RAW_LOC).
  bool BudgetContextSafe {false};
  uint64_t BudgetMemoryPages {0};
  bool Compat32 {false};
  bool EnableMultiblock {false};
  // True ONLY when a single-block decode is provably closed with no
  // in-region multi-block continuation (e.g. ends in ret/syscall/indirect
  // jmp/out-of-region direct jmp with no in-region conditional target).
  // Required to authorize cross-mode common-frontend reuse into MultiBlockJIT.
  bool MultiblockClosed {false};
  bool EnableTailChaining {false};
  bool HoistFastMemHelpers {false};
  bool ElideStraightlineBudgetCheck {false};
  bool InlineExternalTLB {false};
  bool ReadOnlyMemory {false};
  bool TrapFlagOrSingleStep {false};
  uint8_t AddressMode {0};
  uint8_t DispatchMode {0};

  // Explicit region role to prevent single-block/multi-block masquerading.
  FrontendRegionKind RegionKind {FrontendRegionKind::SingleBlockColdProbe};

  // Validity, page authorization, and frontend session binding.
  uint64_t CodePageEpoch {0};
  uint64_t PageAuthFlags {0};
  uint64_t SessionId {0};
};

// Zero-copy key view for hot consumer misses & producer reject fast-paths.
// Avoids allocating/copying GuestBytes into a std::vector on non-reused blocks.
struct ColdFrontendReuseKeyView {
  uint8_t GuestArch {0};
  uint64_t EntryPC {0};
  uint64_t BasePC {0};

  uint32_t RegionCodeSize {0};
  uint32_t DecodedBytes {0};
  bool HasPage2 {false};
  uint64_t Page2Base {0};
  uint32_t Page2Size {0};

  const uint8_t* GuestBytesPtr {nullptr};
  size_t GuestBytesSize {0};
  // Optional second-page guest bytes for exact-mode HasPage2 validation.
  const uint8_t* Page2BytesPtr {nullptr};
  size_t Page2BytesSize {0};

  // Optional exact decoded guest byte sub-ranges [Offset, Offset + Span)
  // relative to BasePC (Page1) and Page2Base (Page2).
  // Supports backward branches before EntryPC (Page1Offset < EntryPC - BasePC)
  // and mid-page cross-page targets (Page2Offset > 0).
  // Span == 0 means "store/match full GuestBytesSize / Page2BytesSize".
  // Strictly fail-closed: when Span == 0, Offset MUST be 0; when Span > 0,
  // Offset <= BytesSize && Span <= BytesSize - Offset; lookup requires
  // Query.BytesSize >= StoredOffset + StoredSpan and checks the exact sub-range.
  uint32_t ProvenPage1Offset {0};
  uint32_t ProvenPage1SpanBytes {0};
  uint32_t ProvenPage2Offset {0};
  uint32_t ProvenPage2SpanBytes {0};

  uint32_t MaxInstructions {0};
  uint32_t SnapshotLimitDowngradedFrom {0};
  bool BudgetContextSafe {false};
  uint64_t BudgetMemoryPages {0};
  bool Compat32 {false};
  bool EnableMultiblock {false};
  bool MultiblockClosed {false};
  bool EnableTailChaining {false};
  bool HoistFastMemHelpers {false};
  bool ElideStraightlineBudgetCheck {false};
  bool InlineExternalTLB {false};
  bool ReadOnlyMemory {false};
  bool TrapFlagOrSingleStep {false};
  uint8_t AddressMode {0};
  uint8_t DispatchMode {0};

  FrontendRegionKind RegionKind {FrontendRegionKind::SingleBlockColdProbe};

  uint64_t CodePageEpoch {0};
  uint64_t PageAuthFlags {0};
  uint64_t SessionId {0};
};

[[nodiscard]] inline ColdFrontendReuseKeyView MakeKeyView(const ColdFrontendReuseKey& K) noexcept {
  ColdFrontendReuseKeyView V {};
  V.GuestArch = K.GuestArch;
  V.EntryPC = K.EntryPC;
  V.BasePC = K.BasePC;
  V.RegionCodeSize = K.RegionCodeSize;
  V.DecodedBytes = K.DecodedBytes;
  V.HasPage2 = K.HasPage2;
  V.Page2Base = K.Page2Base;
  V.Page2Size = K.Page2Size;
  V.GuestBytesPtr = K.GuestBytes.data();
  V.GuestBytesSize = K.GuestBytes.size();
  V.MaxInstructions = K.MaxInstructions;
  V.SnapshotLimitDowngradedFrom = K.SnapshotLimitDowngradedFrom;
  V.BudgetContextSafe = K.BudgetContextSafe;
  V.BudgetMemoryPages = K.BudgetMemoryPages;
  V.Compat32 = K.Compat32;
  V.EnableMultiblock = K.EnableMultiblock;
  V.MultiblockClosed = K.MultiblockClosed;
  V.EnableTailChaining = K.EnableTailChaining;
  V.HoistFastMemHelpers = K.HoistFastMemHelpers;
  V.ElideStraightlineBudgetCheck = K.ElideStraightlineBudgetCheck;
  V.InlineExternalTLB = K.InlineExternalTLB;
  V.ReadOnlyMemory = K.ReadOnlyMemory;
  V.TrapFlagOrSingleStep = K.TrapFlagOrSingleStep;
  V.AddressMode = K.AddressMode;
  V.DispatchMode = K.DispatchMode;
  V.RegionKind = K.RegionKind;
  V.CodePageEpoch = K.CodePageEpoch;
  V.PageAuthFlags = K.PageAuthFlags;
  V.SessionId = K.SessionId;
  return V;
}

// Verified frontend result payload and exact boundary/exception metadata.
struct ColdFrontendArtifact {
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  bool HasTrailingPartialInsn {false};
  bool WasPostRA {false};
  bool MultiblockClosed {false};
  // Nonzero (32) ONLY when the producer proved a complete, closed,
  // non-truncated, terminal-exit single block strictly shorter than 32.
  uint32_t ProducerMaxInstructions {0};
  std::vector<uint8_t> Payload {};
};

struct ColdFrontendReuseStats {
  uint64_t Hits {0};
  uint64_t Misses {0};
  uint64_t RejectMultiblock {0};
  uint64_t RejectBytes {0};
  uint64_t RejectOptions {0};
  uint64_t RejectBoundary {0};
  uint64_t RejectEpoch {0};
  uint64_t RejectPageAuth {0};
  uint64_t RejectSession {0};
  uint64_t RejectArch {0};
  uint64_t Evictions {0};
  uint64_t ByteBudgetEvictions {0};
  uint64_t SecondChancePromotions {0};
  uint64_t Invalidations {0};
};

// Standalone bounded LRU cache for one-shot cold-probe-fallback-to-JIT
// frontend result reuse. Strictly read-safe and fail-closed on any mismatch.
//
// Integration contract (for GuestIRCompiler wiring):
//   1. After a cold probe completes frontend decode/IR and declines, call
//      Store(Key, Artifact) with the exact GuestBytes, boundaries, options,
//      CodePageEpoch, PageAuthFlags, SessionId, and RegionKind.
//   2. On immediate JIT fallback, call Take(QueryKey, OutArtifact, OutReason).
//      Take consumes the entry on hit so stale probe IR cannot linger.
//   3. On SMC/munmap/mprotect/epoch bump/session teardown, call the matching
//      Invalidate* method.
class ColdFrontendReuseCache {
public:
  // Lazy flat-slot allocation (0 heap bytes until Store); 2048 avoids
  // cross-exec thrashing across ~1k-2k BusyBox blocks.
  static constexpr size_t kDefaultMaxEntries = 2048U;
  static constexpr size_t kDefaultMaxTotalBytes = 16U * 1024U * 1024U;
  static constexpr size_t kDefaultMaxSingleEntryBytes = 256U * 1024U;

  explicit ColdFrontendReuseCache(size_t MaxEntries = kDefaultMaxEntries,
                                  size_t MaxTotalBytes = kDefaultMaxTotalBytes) noexcept;

  // Store a verified frontend artifact under Key. Replaces an existing entry
  // with identical (EntryPC, BasePC, SessionId, RegionKind) or evicts LRU.
  // Returns false if Capacity() == 0 or Key fails structural checks.
  bool Store(const ColdFrontendReuseKey& Key, const ColdFrontendArtifact& Artifact);

  // One-shot consume: returns true and moves Artifact into OutArtifact only on
  // 100% exact match (preferring same SessionId). Erases the entry on hit.
  // Leaves OutArtifact untouched on miss/reject and sets OutReason.
  [[nodiscard]] bool Take(const ColdFrontendReuseKey& Key,
                          ColdFrontendArtifact& OutArtifact,
                          ReuseRejectReason& OutReason);

  // Non-consuming exact-match check (does not mutate LRU order or stats).
  [[nodiscard]] bool Peek(const ColdFrontendReuseKey& Key,
                          ColdFrontendArtifact& OutArtifact,
                          ReuseRejectReason& OutReason) const;

  // Sound common-frontend one-shot consume for cold-probe-decline -> JIT
  // fallback. Enforces ALL frontend dimensions (arch, PCs, region bounds,
  // Page2, exact GuestBytes, MaxInstructions, Compat32,
  // TrapFlagOrSingleStep, CodePageEpoch, PageAuthFlags, SessionId). Allows
  // pure CIR-export / Wasm-backend options (ReadOnlyMemory on JIT fallback,
  // EnableTailChaining, HoistFastMemHelpers, ElideStraightlineBudgetCheck,
  // InlineExternalTLB, AddressMode, DispatchMode) to differ so callers lower
  // with the QUERY's backend options. Probe-to-probe ReadOnlyMemory stays strict. Cross-mode
  // SingleBlockColdProbe -> MultiBlockJIT requires Stored.MultiblockClosed.
  [[nodiscard]] bool TakeCommonFrontend(const ColdFrontendReuseKey& Key,
                                        ColdFrontendArtifact& OutArtifact,
                                        ReuseRejectReason& OutReason);

  // Non-consuming common-frontend compatibility check.
  [[nodiscard]] bool PeekCommonFrontend(const ColdFrontendReuseKey& Key,
                                        ColdFrontendArtifact& OutArtifact,
                                        ReuseRejectReason& OutReason) const;

  // Zero-copy span-based one-shot consume (zero GuestBytes alloc/copy/hash on miss).
  [[nodiscard]] bool LookupAndTakeView(const ColdFrontendReuseKeyView& Key,
                                       ColdFrontendArtifact& OutArtifact,
                                       ReuseRejectReason& OutReason,
                                       bool AllowCommonFrontend = false);

  // Repeatable non-destructive cross-exec lookup APIs: keep the entry cached,
  // promote to MRU, and increment Hits without erasing or re-capturing.
  // Invalidated strictly by Invalidate*, epoch/auth change, or bytes mismatch.
  [[nodiscard]] bool LookupReusableView(const ColdFrontendReuseKeyView& Key,
                                        ColdFrontendArtifact& OutArtifact,
                                        ReuseRejectReason& OutReason,
                                        bool AllowCommonFrontend = false);
  [[nodiscard]] bool PeekReusableView(const ColdFrontendReuseKeyView& Key,
                                      ColdFrontendArtifact& OutArtifact,
                                      ReuseRejectReason& OutReason,
                                      bool AllowCommonFrontend = false) const;
  // Zero-copy non-owning pointer into the cached slot (valid until next mutating call).
  [[nodiscard]] const ColdFrontendArtifact* LookupReusableDirect(
      const ColdFrontendReuseKeyView& Key,
      ReuseRejectReason& OutReason,
      bool AllowCommonFrontend = false) noexcept;

  size_t InvalidateAll() noexcept;
  size_t InvalidateByPC(uint64_t PC) noexcept;
  size_t InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept;
  size_t InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept;
  size_t InvalidateSession(uint64_t SessionId) noexcept;

  // Inline O(1) pre-filter (16384-bit / 2 KiB L1D-resident, 2 independent
  // bits) so callers skip ALL key construction, GuestBytes copy, and hashing
  // on non-reused JIT compiles (never false-negative; Z3 W447).
  [[nodiscard]] bool MayContainEntryPC(uint64_t EntryPC) const noexcept {
    if (ActiveCount_ == 0U) {
      return false;
    }
    const uint32_t B1 = GuestPCBloomBit(EntryPC);
    const uint32_t B2 = GuestPCBloomBit2(EntryPC);
    return ((PcBloom_[B1 >> 6] >> (B1 & 63U)) & 1ULL) != 0ULL &&
           ((PcBloom_[B2 >> 6] >> (B2 & 63U)) & 1ULL) != 0ULL;
  }
  // O(1) zero-hash PC and 4 KiB page filters (never false-negative).
  [[nodiscard]] bool HasEntryForGuestPC(uint64_t EntryPC) const noexcept {
    return MayContainEntryPC(EntryPC);
  }
  [[nodiscard]] bool HasEntryOnPage(uint64_t Address) const noexcept;
  [[nodiscard]] size_t IndexTableSize() const noexcept { return PcIndex_.size(); }
  [[nodiscard]] size_t Size() const noexcept { return ActiveCount_; }
  [[nodiscard]] size_t SlotStorageSize() const noexcept { return Slots_.size(); }
  [[nodiscard]] size_t Capacity() const noexcept { return MaxEntries_; }
  void SetMaxTotalBytes(size_t MaxBytes) noexcept { MaxTotalBytes_ = MaxBytes; }
  [[nodiscard]] size_t MaxTotalBytes() const noexcept { return MaxTotalBytes_; }
  void SetMaxSingleEntryBytes(size_t MaxBytes) noexcept { MaxSingleEntryBytes_ = MaxBytes; }
  [[nodiscard]] size_t MaxSingleEntryBytes() const noexcept { return MaxSingleEntryBytes_; }
  [[nodiscard]] size_t TotalStorageBytes() const noexcept { return TotalStorageBytes_; }
  [[nodiscard]] const ColdFrontendReuseStats& Stats() const noexcept { return Stats_; }
  void ResetStats() noexcept { Stats_ = {}; }

  // Pure helper validating single-block vs multi-block compatibility.
  // Cross-mode SingleBlockColdProbe -> MultiBlockJIT requires StoredMultiblockClosed.
  [[nodiscard]] static bool IsRegionKindCompatible(FrontendRegionKind StoredKind,
                                                   bool StoredMultiblock,
                                                   FrontendRegionKind QueryKind,
                                                   bool QueryMultiblock,
                                                   bool StoredMultiblockClosed = false) noexcept;
  [[nodiscard]] static bool IsKeyWellFormed(const ColdFrontendReuseKey& Key) noexcept;
  [[nodiscard]] static bool IsKeyViewWellFormed(const ColdFrontendReuseKeyView& Key) noexcept;
  [[nodiscard]] static ReuseRejectReason ValidateMatch(const ColdFrontendReuseKey& Stored,
                                                       const ColdFrontendReuseKey& Query,
                                                       bool AllowCommonFrontend = false,
                                                       const ColdFrontendArtifact* StoredArtifact = nullptr) noexcept;
  [[nodiscard]] static ReuseRejectReason ValidateMatchView(const ColdFrontendReuseKey& Stored,
                                                           const ColdFrontendReuseKeyView& Query,
                                                           bool AllowCommonFrontend = false,
                                                           const ColdFrontendArtifact* StoredArtifact = nullptr) noexcept;
  // Variant accepting externally-stored GuestBytes (e.g. compact single-buffer DirectSlot)
  // and optional precomputed hashes to reject tampered bytes before memcmp.
  [[nodiscard]] static ReuseRejectReason ValidateMatchViewWithBytes(
      const ColdFrontendReuseKey& Stored,
      const uint8_t* StoredBytesPtr,
      size_t StoredBytesSize,
      const ColdFrontendReuseKeyView& Query,
      bool AllowCommonFrontend = false,
      const ColdFrontendArtifact* StoredArtifact = nullptr,
      uint64_t StoredBytesHash = 0ULL,
      uint64_t QueryBytesHash = 0ULL,
      bool AllowSpanPrefix = false,
      size_t StoredBytesOffset = 0U,
      bool DeferPage2BoundaryCheck = false) noexcept;
  [[nodiscard]] static bool RangesOverlap(uint64_t ABase, uint64_t ASize,
                                          uint64_t BBase, uint64_t BSize) noexcept;
  [[nodiscard]] static bool PointInRange(uint64_t Point, uint64_t Base, uint64_t Size) noexcept;
  static constexpr uint32_t kPcBloomBits = 16384U;
  static constexpr uint32_t kPcBloomWords = 256U;
  static constexpr uint32_t kPcBloomMask = 16383U;
  [[nodiscard]] static uint32_t GuestPCBloomBit(uint64_t EntryPC) noexcept {
    const uint64_t H = EntryPC * 11400714819323198485ULL;
    return static_cast<uint32_t>((H >> 50) & kPcBloomMask);
  }
  [[nodiscard]] static uint32_t GuestPCBloomBit2(uint64_t EntryPC) noexcept {
    uint64_t H = EntryPC * 11400714819323198485ULL;
    H = (H ^ (H >> 32)) * 0xbf58476d1ce4e5b9ULL;
    return static_cast<uint32_t>((H >> 50) & kPcBloomMask);
  }
  [[nodiscard]] static uint32_t PageBloomBit(uint64_t Address) noexcept {
    const uint64_t Page = Address >> 12;
    const uint64_t H = Page * 11400714819323198485ULL;
    return static_cast<uint32_t>((H >> 56) & 255U);
  }
  [[nodiscard]] static uint64_t MixPC64(uint64_t EntryPC) noexcept {
    uint64_t X = EntryPC;
    X ^= X >> 30;
    X *= 0xbf58476d1ce4e5b9ULL;
    X ^= X >> 27;
    X *= 0x94d049bb133111ebULL;
    X ^= X >> 31;
    return X;
  }
  // Strict-aliasing-clean 8-byte word-unrolled hash (zero UB under UBSan).
  // Never used alone for equality; exact byte-by-byte compare still runs.
  [[nodiscard]] static uint64_t HashGuestBytes64(const uint8_t* Data, size_t Size) noexcept;
  [[nodiscard]] static uint64_t HashGuestBytes64(const std::vector<uint8_t>& Bytes) noexcept;

private:
  static constexpr uint32_t kInvalidSlotIdx = 0xFFFFFFFFU;
  struct Entry {
    ColdFrontendReuseKey Key;
    ColdFrontendArtifact Artifact;
  };
  struct SlotNode {
    uint32_t Prev {kInvalidSlotIdx};
    uint32_t Next {kInvalidSlotIdx};
    bool Active {false};
    uint8_t ReuseToken {0}; // Saturating second-chance token (0 for one-shot stores).
    uint64_t BytesHash {0};
    size_t StoredBytes {0};
    Entry Data {};
  };
  static constexpr uint32_t kMaxEvictScan = 4U;
  static constexpr uint8_t kMaxReuseToken = 4U;

  void RecordReject(ReuseRejectReason Reason) noexcept;
  void SetPcBloomBit(uint64_t EntryPC) noexcept;
  void SetPageBloomForKey(const ColdFrontendReuseKey& Key) noexcept;
  void SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept;
  void RebuildFilters() noexcept;
  void RebuildIndex() noexcept;
  void EnsureIndexCapacity();
  void IndexInsert(uint32_t SlotIdx) noexcept;
  void IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept;
  [[nodiscard]] bool PageRangeMayHit(uint64_t Base, uint64_t Size) const noexcept;
  void UnlinkActive(uint32_t Idx) noexcept;
  void PushFrontActive(uint32_t Idx) noexcept;
  void MoveToFront(uint32_t Idx) noexcept;
  uint32_t SelectEvictionVictim(uint32_t ExcludeIdx = kInvalidSlotIdx) noexcept;
  void FreeActiveSlotNoRebuild(uint32_t Idx) noexcept;
  uint32_t FindBestCandidate(const ColdFrontendReuseKeyView& Query,
                             ReuseRejectReason& OutReason,
                             bool AllowCommonFrontend = false) const noexcept;

  size_t MaxEntries_ {kDefaultMaxEntries};
  size_t MaxTotalBytes_ {kDefaultMaxTotalBytes};
  size_t MaxSingleEntryBytes_ {kDefaultMaxSingleEntryBytes};
  size_t TotalStorageBytes_ {0};
  uint64_t PcBloom_[kPcBloomWords] {}; // 16384-bit (2 KiB) PC bloom filter.
  uint64_t PageBloom_[4] {};       // 256-bit 4 KiB page bloom filter.
  bool PageBloomSaturated_ {false};
  size_t EvictsSinceBloomRefresh_ {0};
  std::vector<SlotNode> Slots_ {}; // Flat intrusive LRU (zero per-entry node heap allocs).
  std::vector<uint32_t> PcIndex_ {}; // Flat power-of-2 open-addressed EntryPC index (backward-shift delete).
  uint32_t Head_ {kInvalidSlotIdx}; // MRU
  uint32_t Tail_ {kInvalidSlotIdx}; // LRU
  uint32_t FreeHead_ {kInvalidSlotIdx};
  size_t ActiveCount_ {0};
  ColdFrontendReuseStats Stats_ {};
};

} // namespace Wafex::GuestIR
