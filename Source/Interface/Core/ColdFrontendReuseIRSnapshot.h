// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/ColdFrontendReuseCache.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <vector>

namespace FEXCore::Frontend {
class Decoder;
}
namespace FEXCore::IR {
class IRListView;
}

namespace Wafex::GuestIR {

// Exact tight [Offset, Offset + SpanBytes) decoded guest byte bounds relative
// to Page1BasePC and Page2BasePC. Handles backward branches before EntryPC on
// Page1 and arbitrary mid-page targets on Page2.
struct ExactDecodedPageSpans {
  bool Sound {false};
  uint32_t Page1Offset {0};
  uint32_t Page1SpanBytes {0};
  bool HasPage2 {false};
  uint32_t Page2Offset {0};
  uint32_t Page2SpanBytes {0};
};

// Fail-closed helper computing tight [Offset, Span) across ALL decoded blocks
// in Decoder->GetDecodedBlockInfo(). On any error (null, empty blocks,
// BlockStatus != SUCCESS, Size == 0, HasTrailingPartialInsn, overflow, overlap,
// block or CodePage outside Page1/Page2), fails closed returning Sound=false
// with full [0, Page1Size) / [0, Page2Size).
[[nodiscard]] ExactDecodedPageSpans ComputeExactDecodedPageSpans(
    const FEXCore::Frontend::Decoder* Decoder,
    uint64_t Page1BasePC,
    size_t Page1Size,
    bool HasPage2,
    uint64_t Page2BasePC,
    size_t Page2Size,
    bool HasTrailingPartialInsn = false) noexcept;

// Bitfield flags for ColdFrontendSnapshotMeta::SnapshotMarkerFlags preserving
// SnapshotLimit isolation markers (e.g., isolated_rmw / isolated_split_store)
// across cached hits so callers never silently drop isolation semantics.
inline constexpr uint32_t kSnapshotMarkerNone = 0U;
inline constexpr uint32_t kSnapshotMarkerIsolatedRmw = 1U << 0;
inline constexpr uint32_t kSnapshotMarkerIsolatedSplitStore = 1U << 1;
// Optional un-inlined caller shape in the snapshot marker word. Bits [2,8)
// hold the instruction count and [8,21) the byte length. Zero means no hint.
inline constexpr unsigned kSnapshotCallerCountShift = 2;
inline constexpr unsigned kSnapshotCallerLengthShift = 8;

struct ColdFrontendSnapshotMeta {
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  bool HasTrailingPartialInsn {false};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};
  uint32_t VerifiedSnapshotReads {0};
  uint32_t VerifiedMarkerCount {0};
  bool MultiblockClosed {false};
  // Nonzero (32) only when decoder proved a complete closed 32-insn probe
  // with a terminal exit (Return or indirect dynamic jump).
  uint32_t ProducerMaxInstructions {0};
  // Optional DirectCallSite metadata preserved across exact MultiBlockJIT hits
  // (all 0 when absent; avoids re-scanning Thread->FrontendDecoder).
  uint32_t CallSiteInsns {0};
  uint32_t CallSiteBytes {0};
  uint64_t CallSiteTarget {0};
  // Optional SnapshotLimit isolation markers (kSnapshotMarker* bitfield).
  uint32_t SnapshotMarkerFlags {kSnapshotMarkerNone};
  // Verified Page2 span metadata preserved across HasPage2 hits (zero wire change — Z3 W501).
  uint32_t VerifiedPage2Offset {0};
  uint32_t VerifiedPage2SpanBytes {0};
};

// Deep-copy, arena-independent snapshot of a FEXCore::IR::IRListView.
// Owns 16-byte-aligned copies of both Data and ListData buffers so it remains
// valid even after the originating FEX thread's IREmitter is overwritten.
struct CapturedIRListSnapshot {
  static constexpr size_t kMaxDataBytes = 256U * 1024U;
  static constexpr size_t kMaxListBytes = 256U * 1024U;
  static constexpr size_t kBufferAlignment = 16U;
  static constexpr uint32_t kPayloadMagic = 0x53495243U; // "CRIS"
  static constexpr uint32_t kPayloadVersion = 4U;

  struct AlignedDeleter {
    void operator()(uint8_t* Ptr) const noexcept {
      if (Ptr) {
#if defined(__STDCPP_DEFAULT_NEW_ALIGNMENT__) && __STDCPP_DEFAULT_NEW_ALIGNMENT__ >= 16
        ::operator delete[](Ptr);
#else
        ::operator delete[](Ptr, std::align_val_t{kBufferAlignment});
#endif
      }
    }
  };

  using AlignedBuffer = std::unique_ptr<uint8_t[], AlignedDeleter>;

  AlignedBuffer Data {};
  size_t DataSize {0};
  size_t DataCapacity {0};
  AlignedBuffer ListData {};
  size_t ListSize {0};
  size_t ListCapacity {0};
  // Optional single contiguous 16-byte-aligned slot buffer holding
  // [Page1GuestBytes | Page2GuestBytes | pad16 | IRData | pad16 | IRList]
  // (1 allocation instead of 3-4).
  AlignedBuffer CompactStorage {};
  const uint8_t* SlabBase {nullptr}; // Non-owning view into session ImportSlabs_ (Z3 W483).
  size_t CompactCapacity {0};
  size_t CompactUsedBytes {0};
  size_t GuestBytesSize {0};
  size_t Page2BytesSize {0};
  size_t DataOffset {0};
  size_t ListOffset {0};

  [[nodiscard]] const uint8_t* CompactBase() const noexcept {
    return CompactStorage ? CompactStorage.get() : SlabBase;
  }
  [[nodiscard]] bool HasCompactStorage() const noexcept {
    return CompactStorage != nullptr || SlabBase != nullptr;
  }
  [[nodiscard]] const uint8_t* DataPtr() const noexcept {
    const uint8_t* Base = CompactBase();
    return Base ? (Base + DataOffset) : Data.get();
  }
  [[nodiscard]] const uint8_t* ListPtr() const noexcept {
    const uint8_t* Base = CompactBase();
    return Base ? (Base + ListOffset) : ListData.get();
  }
  [[nodiscard]] const uint8_t* GuestBytesPtr() const noexcept {
    return CompactBase();
  }
  [[nodiscard]] const uint8_t* Page2BytesPtr() const noexcept {
    const uint8_t* Base = CompactBase();
    return (Base && Page2BytesSize > 0U) ? (Base + GuestBytesSize) : nullptr;
  }

  bool WasPostRA {false};
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  bool HasTrailingPartialInsn {false};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};
  uint32_t VerifiedSnapshotReads {0};
  uint32_t VerifiedMarkerCount {0};
  bool MultiblockClosed {false};
  uint32_t ProducerMaxInstructions {0};
  uint32_t CallSiteInsns {0};
  uint32_t CallSiteBytes {0};
  uint64_t CallSiteTarget {0};
  uint32_t SnapshotMarkerFlags {kSnapshotMarkerNone};
  // Cached structural rebindability proof mask (Z3 W442). Computed strictly
  // from the actual immutable IR at Store/Import time (NEVER trusted from wire
  // bytes) and keyed by ProvenRebindSourcePC to skip full IR re-walk on hits.
  static constexpr uint8_t kRebindMaskNone = 0U;
  static constexpr uint8_t kRebindMaskStrict = 1U << 0;
  static constexpr uint8_t kRebindMaskPieRipRel = 1U << 1;
  static constexpr uint8_t kRebindMaskPieExact64 = 1U << 2;
  static constexpr uint8_t kRebindMaskPieExact64Syscall = 1U << 3;
  uint8_t ProvenRebindPolicyMask {0};
  uint64_t ProvenRebindSourcePC {0};

  [[nodiscard]] bool IsValid() const noexcept;
  // Precompute & cache ProvenRebindPolicyMask on an immutable snapshot for
  // standalone TryRebindFrontendIRToPCInto callers (returns computed mask).
  uint8_t PrecomputeRebindPolicyMask(uint64_t ExpectedEntryPC,
                                     bool AllowExact64Call,
                                     bool HasPage2 = false,
                                     bool AllowSyscall = false) noexcept;
  // Direct IRListView overload avoiding RestoreIRListView() on cold Store (Z3 W444).
  [[nodiscard]] static uint8_t ComputeRebindPolicyMaskFromView(
      const FEXCore::IR::IRListView& IRView,
      uint64_t ExpectedEntryPC,
      bool AllowExact64Call,
      bool HasPage2 = false,
      bool AllowSyscall = false) noexcept;

  // Restore an IRListView backed strictly by this snapshot's owned buffers.
  // Caller must ensure IsValid() is true and keep *this alive while using the view.
  [[nodiscard]] FEXCore::IR::IRListView RestoreIRListView() const;

  // Serialize/deserialize into ColdFrontendArtifact::Payload with strict header,
  // alignment, bounds, and WasPostRA consistency checks.
  [[nodiscard]] bool SerializePayload(std::vector<uint8_t>& OutPayload) const;
  [[nodiscard]] static bool DeserializePayload(const std::vector<uint8_t>& Payload,
                                               CapturedIRListSnapshot& OutSnapshot);

  // Deep-copy an existing IRListView into OutSnapshot (reads WasPostRA directly
  // from IRView.PostRA() and never relabels Pre-RA as Post-RA or vice versa).
  [[nodiscard]] static bool CaptureIRListView(const FEXCore::IR::IRListView& IRView,
                                              const ColdFrontendSnapshotMeta& Meta,
                                              CapturedIRListSnapshot& OutSnapshot);

  // Deep-copy into OutSnapshot reusing existing aligned Data/ListData
  // capacity when large enough (1 memcpy per buffer, 0 steady-state allocs).
  [[nodiscard]] static bool CaptureIRListViewInto(const FEXCore::IR::IRListView& IRView,
                                                  const ColdFrontendSnapshotMeta& Meta,
                                                  CapturedIRListSnapshot& OutSnapshot);

  // Single-allocation compact capture into OutSnapshot.CompactStorage:
  // [Page1GuestBytes | Page2GuestBytes | pad16 | IRData | pad16 | IRList]
  // (reuses capacity on recycle).
  [[nodiscard]] static bool CaptureIRListViewCompactInto(const FEXCore::IR::IRListView& IRView,
                                                         const ColdFrontendSnapshotMeta& Meta,
                                                         const uint8_t* GuestBytesPtr,
                                                         size_t GuestBytesLen,
                                                         CapturedIRListSnapshot& OutSnapshot);
  [[nodiscard]] static bool CaptureIRListViewCompactWithPage2Into(
      const FEXCore::IR::IRListView& IRView,
      const ColdFrontendSnapshotMeta& Meta,
      const uint8_t* Page1BytesPtr,
      size_t Page1BytesLen,
      const uint8_t* Page2BytesPtr,
      size_t Page2BytesLen,
      CapturedIRListSnapshot& OutSnapshot);

  // Convenience helpers bridging directly to ColdFrontendArtifact.
  [[nodiscard]] static bool CaptureToArtifact(const FEXCore::IR::IRListView& IRView,
                                              const ColdFrontendSnapshotMeta& Meta,
                                              ColdFrontendArtifact& OutArtifact);
  [[nodiscard]] static bool RestoreFromArtifact(const ColdFrontendArtifact& Artifact,
                                                CapturedIRListSnapshot& OutSnapshot);

  // Single-pass fused tail-first classifier returning both reuse predicates.
  // Rejects multi-block (BlockCount != 1) and non-terminal tail ops in O(1)
  // before scanning the block body.
  struct ClosedBlockClassification {
    bool MultiblockClosed {false};
    bool TerminalExitForBudgetProof {false};
  };
  [[nodiscard]] static ClosedBlockClassification ClassifyClosedBlockForReuse(
      const FEXCore::IR::IRListView& IRView,
      uint64_t BasePC,
      size_t CodeSize,
      bool HasPage2) noexcept;

  // Strictly fail-closed check authorizing cross-mode common-frontend reuse
  // from a single-block cold probe into MultiBlockJIT. Returns true ONLY
  // when !HasPage2, CodeSize > 0, BlockCount == 1, no OP_CONDJUMP/OP_JUMP,
  // no out-of-range/OP_DUMMY opcode, no OP_SYSCALL/OP_WASMSYSCALL, non-empty
  // block, and the single exit is Return or a truly indirect dynamic jump
  // (rejects ALL calls including indirect CALL because FEX multiblock decodes
  // the fallthrough continuation block after CALL; rejects all numeric direct
  // jumps and syscalls).
  [[nodiscard]] static bool IsIRViewMultiblockClosed(const FEXCore::IR::IRListView& IRView,
                                                     uint64_t BasePC,
                                                     size_t CodeSize,
                                                     bool HasPage2) noexcept;

  // Stronger check required to stamp ProducerMaxInstructions=32 for the
  // narrow 32 -> 64 budget equivalence proof: single block, no CONDJUMP/JUMP,
  // no OP_DUMMY, and single OP_EXITFUNCTION that is Return or truly indirect
  // dynamic jump (BranchHint::None only; strictly rejects ALL BranchHint::Call
  // exits including indirect calls, numeric jumps, syscalls, and fallthrough).
  [[nodiscard]] static bool IsTerminalExitForBudgetProof(
      const FEXCore::IR::IRListView& IRView) noexcept;
};

struct ColdProbeFallbackStats {
  uint64_t ProducerStores {0};
  uint64_t ProducerRejects {0};
  uint64_t ProducerSkippedIneligible {0};
  uint64_t ConsumerHits {0};
  uint64_t ConsumerMisses {0};
  uint64_t ConsumerRejects {0};
  uint64_t Invalidations {0};
  uint64_t ExactRepeatableStores {0};
  uint64_t ExactRepeatableHits {0};
  uint64_t CommonFrontendRepeatableHits {0};
  uint64_t DiffPCHits {0};
  uint64_t DiffPCMisses {0};
  uint64_t DiffPCRejects {0};
  uint64_t DiffPCPageCrossRejects {0};
  uint64_t DiffPCBlindPrefixMisses {0};
  uint64_t DiffPCProbes {0};
  uint64_t ImmediateHandoffHits {0};
};

// Zero-alloc summary separating frontend reuse hits (decode/RA skipped) from
// actual backend Wasm module installs still required (ExternalMM MTrack scope — Z3 W473).
struct ReuseVsInstallSummary {
  uint64_t LookupAttempts {0};
  uint64_t SamePCHits {0};
  uint64_t DiffPCHits {0};
  uint64_t ContentOrOptionMisses {0};
  uint64_t RebindDeclines {0};
};

// Zero-overhead read-only audit of DiffPC prefix bucket depth & decline counters (Z3 W474).
struct DiffPCCollisionAudit {
  uint64_t DiffPCProbes {0};
  uint64_t PageCrossRejects {0};
  uint64_t RebindDeclines {0};
  size_t TierCounts[4] {0, 0, 0, 0};
  size_t PrefixIndexSize {0};
  uint32_t TopPrefix4 {0};
  size_t TopPrefix4Count {0};
  size_t MaxBucketBefore {0};
  double AvgBucketBefore {0.0};
  size_t MaxBucketAfter {0};
  double AvgBucketAfter {0.0};
};

// Lightweight phase breakdown of the most recent ImportBatchBlobPoolLZ call (Z3 W478/W481).
struct ImportSplitAudit {
  double HuffDecodeMs {0.0};
  double HashMs {0.0};
  double Pass1ValidateMs {0.0};
  double BlobInternMs {0.0};
  double SlotCopyMs {0.0};
  double IndexInsertMs {0.0};
  double ChecksumMs {0.0};
  double Pass1CopyMs {0.0};
  double Pass1AnalyzeMs {0.0};
};

// Lightweight phase breakdown of the most recent ExportBatchBlobPoolLZChunk call (Z3 W480/W481/W491).
struct ExportSplitAudit {
  double BlobDedupMs {0.0};
  double BlobCompMs {0.0};
  double HdrSerMs {0.0};
  double IRGatherMs {0.0};
  double HuffEncodeMs {0.0};
  double ChecksumMs {0.0};
  size_t BlobRawBytes {0};
  size_t BlobCompBytes {0};
};

// Lightweight phase breakdown of TryRebindFrontendIRToPCInto /
// TryReuseByContentBlindDifferentPCView (opt-in on session so default hot path
// stays free of clock syscalls — Z3 W487).
struct RebindSplitAudit {
  double LookupMs {0.0};   // Bloom + Prefix4Index + guest-byte verification (0 for direct calls).
  double CopyMs {0.0};     // EnsureAlignedCapacity + Data+List memcpy (or LZ77 split decode / HotTier copy).
  double RelocMs {0.0};    // Policy/pre-verify check + BoundaryPC/CallSiteTarget relocation math.
  double FinalizeMs {0.0}; // Metadata copy + OriginalRIP patch + OutMeta/MoveToFront.
};

// Policy controlling which structurally proven PC-relative shapes are allowed
// during different-PC frontend IR rebinding. Defaults preserve strict W436
// conservatism; PIE exact-mode callers may opt into RIP-relative data refs
// and exact 64->64 MultiBlockJIT call rel32 (NEVER 32->64 BudgetProof CALL).
struct FrontendPCRebindPolicy {
  bool AllowRipRelativeData {false};
  bool AllowExact64Call {false};
  bool AllowSyscall {false};
  // Opt-in proof for CallSiteInsns != 0 leaf-inlined call rel32 when 100% of
  // [CallSiteTarget, CallSiteTarget + CallSiteBytes) is strictly contained inside
  // the verified P1/P2 byte span (default false preserves all existing callers;
  // NEVER allows 32->64 live CALL or any out-of-span byte — Z3 W468).
  bool AllowInSpanInlinedCall {false};
};

// Fail-closed structural PC-rebindability analysis & transform for
// same-input-bytes / different-load-address cross-exec frontend IR reuse.
// ZERO numeric value-guessing: OP_CONSTANT and OP_INLINECONSTANT are NEVER
// rewritten; only IRHeader::OriginalRIP (and ExactExceptionBoundaryPC metadata)
// are rebased when every op has proven relative/structural provenance.
enum class FrontendPCRebindRejectReason : uint8_t {
  None = 0,
  InvalidIR,
  NonPostRAOrNull,
  OriginalRIPMismatch,
  PatchableGuestOp,
  PatchSiteNonZero,
  BreakOrFaultPC,
  SyscallOrThunk,
  ValidateCodeBytes,
  RipRelativeDataRef,
  CallExitDisallowed,
  ExitTargetUnproven,
  OffsetOverflow,
  DummyOrUnsupportedOp,
  Compat32Mode,
};

struct FrontendPCRebindReport {
  bool Rebindable {false};
  FrontendPCRebindRejectReason RejectReason {FrontendPCRebindRejectReason::InvalidIR};
  uint32_t NumEntrypointOffsets {0};
  uint32_t NumInlineEntrypointOffsets {0};
  uint32_t NumRipRelDataRefs {0};
  uint32_t NumCallExits {0};
  uint32_t NumReturnExits {0};
  uint32_t NumIndirectExits {0};
  uint32_t NumDirectExitTargets {0};
  uint32_t NumConstantsKeptVerbatim {0};
  uint32_t NumWasmSyscalls {0};
  uint64_t OriginalRIP {0};
};

[[nodiscard]] FrontendPCRebindReport AnalyzeFrontendPCRebindability(
    const FEXCore::IR::IRListView& IRView,
    uint64_t ExpectedEntryPC = 0ULL,
    bool AllowRipRelativeData = false) noexcept;

[[nodiscard]] FrontendPCRebindReport AnalyzeFrontendPCRebindabilityWithPolicy(
    const FEXCore::IR::IRListView& IRView,
    uint64_t ExpectedEntryPC,
    const FrontendPCRebindPolicy& Policy) noexcept;

[[nodiscard]] bool TryRebindFrontendIRToPC(
    const CapturedIRListSnapshot& Source,
    uint64_t SourceEntryPC,
    uint64_t TargetEntryPC,
    CapturedIRListSnapshot& OutRebound,
    FrontendPCRebindReport* OutReport = nullptr,
    bool AllowRipRelativeData = false);

[[nodiscard]] bool TryRebindFrontendIRToPCWithPolicy(
    const CapturedIRListSnapshot& Source,
    uint64_t SourceEntryPC,
    uint64_t TargetEntryPC,
    const FrontendPCRebindPolicy& Policy,
    CapturedIRListSnapshot& OutRebound,
    FrontendPCRebindReport* OutReport = nullptr);

// Zero-alloc reusable-scratch variant: reuses OutRebound.Data/ListData
// capacity when large enough (0 steady-state allocs; Source stays immutable).
[[nodiscard]] bool TryRebindFrontendIRToPCInto(
    const CapturedIRListSnapshot& Source,
    uint64_t SourceEntryPC,
    uint64_t TargetEntryPC,
    const FrontendPCRebindPolicy& Policy,
    CapturedIRListSnapshot& OutRebound,
    FrontendPCRebindReport* OutReport = nullptr,
    RebindSplitAudit* OutAudit = nullptr);

// Producer/consumer helper coupling ColdFrontendReuseCache with deep-copied
// CapturedIRListSnapshot for immediate cold-probe-decline -> JIT-fallback reuse.
class ColdProbeFallbackReuseSession {
public:
  explicit ColdProbeFallbackReuseSession(
      size_t MaxEntries = ColdFrontendReuseCache::kDefaultMaxEntries,
      size_t MaxTotalBytes = ColdFrontendReuseCache::kDefaultMaxTotalBytes) noexcept;

  // Producer: record a declined SingleBlockColdProbe IRListView for immediate
  // compatible SingleBlockJIT fallback. Strictly rejects non-SingleBlockColdProbe
  // keys, EnableMultiblock==true, metadata drift, or malformed/oversized IR.
  bool RecordDeclinedColdProbe(const ColdFrontendReuseKey& Key,
                               const FEXCore::IR::IRListView& IRView,
                               const ColdFrontendSnapshotMeta& Meta);
  // Zero-copy producer path: rejects ineligible probes before ANY GuestBytes
  // allocation, copy, or hash (copies directly into recycled slot on accept).
  bool RecordDeclinedColdProbeView(const ColdFrontendReuseKeyView& Key,
                                   const FEXCore::IR::IRListView& IRView,
                                   const ColdFrontendSnapshotMeta& Meta);

  // Exact-mode repeatable storage (supports MultiBlockJIT with loops, jcc,
  // call rel32, and HasPage2=true with full Page2 byte validation & DirectCallSite
  // metadata). Strictly isolates MultiBlockJIT from SingleBlockColdProbe/JIT.
  bool RecordExactFrontendView(const ColdFrontendReuseKeyView& Key,
                               const FEXCore::IR::IRListView& IRView,
                               const ColdFrontendSnapshotMeta& Meta);

  // Consumer: one-shot exact-match lookup & IR restore for SingleBlockJIT fallback.
  // Rejects EnableMultiblock==true / MultiBlockJIT with MultiblockMismatch.
  [[nodiscard]] bool TryConsumeForJitFallback(const ColdFrontendReuseKey& QueryKey,
                                              CapturedIRListSnapshot& OutSnapshot,
                                              ColdFrontendSnapshotMeta& OutMeta,
                                              ReuseRejectReason& OutReason);

  // Consumer: one-shot common-frontend reuse for production JIT fallback
  // (including closed SingleBlockColdProbe -> MultiBlockJIT with distinct
  // backend options). Caller MUST lower with QueryKey's backend options.
  [[nodiscard]] bool TryConsumeCommonFrontendForJitFallback(
      const ColdFrontendReuseKey& QueryKey,
      CapturedIRListSnapshot& OutSnapshot,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason);

  // Zero-copy span-based consumer lookup (zero GuestBytes alloc/copy/hash on miss).
  [[nodiscard]] bool LookupAndTakeView(const ColdFrontendReuseKeyView& QueryKey,
                                       CapturedIRListSnapshot& OutSnapshot,
                                       ColdFrontendSnapshotMeta& OutMeta,
                                       ReuseRejectReason& OutReason,
                                       bool AllowCommonFrontend = false);
  [[nodiscard]] bool TryConsumeCommonFrontendForJitFallbackView(
      const ColdFrontendReuseKeyView& QueryKey,
      CapturedIRListSnapshot& OutSnapshot,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason);

  // Repeatable non-destructive cross-exec reuse APIs: keep the immutable
  // snapshot cached (ZERO re-capture on 2nd/3rd/4th exec), promote to MRU,
  // increment Hits, and enforce full key/epoch/auth/bytes/BudgetProof guards.
  // Returned view/pointer remains valid until the next mutating session call.
  [[nodiscard]] const CapturedIRListSnapshot* LookupReusableSnapshotView(
      const ColdFrontendReuseKeyView& QueryKey,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason,
      bool AllowCommonFrontend = false) noexcept;
  [[nodiscard]] bool TryReuseCommonFrontendRepeatableView(
      const ColdFrontendReuseKeyView& QueryKey,
      std::optional<FEXCore::IR::IRListView>& OutView,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason);
  [[nodiscard]] bool TryReuseExactRepeatableView(
      const ColdFrontendReuseKeyView& QueryKey,
      std::optional<FEXCore::IR::IRListView>& OutView,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason);

  // Content-addressed same-bytes / different-load-address cross-exec lookup:
  // matches ONLY provably PC-rebindable entries (via structural analysis,
  // zero value-guessing), verifies full guest bytes verbatim, and returns a
  // fresh rebound snapshot for QueryKey.EntryPC without mutating the cache.
  [[nodiscard]] bool TryReuseByContentDifferentPCView(
      const ColdFrontendReuseKeyView& QueryKey,
      CapturedIRListSnapshot& OutRebound,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason,
      const FrontendPCRebindPolicy* Policy = nullptr);
  // O(1) SpanLen-free blind lookup for pre-decode callers (e.g., GuestIRCompiler):
  // uses a 4096-bit Prefix4Bloom_ + Prefix4Index_ (and 256-bit first-byte mask
  // for <4-byte entries) for zero-alloc fast miss, enforces strict 4 KiB
  // page-boundary crossing soundness, and verifies full guest bytes verbatim.
  // OutSourceEntryPC receives the stored entry PC only on a successful match.
  [[nodiscard]] bool TryReuseByContentBlindDifferentPCView(
      const ColdFrontendReuseKeyView& QueryKey,
      CapturedIRListSnapshot& OutRebound,
      ColdFrontendSnapshotMeta& OutMeta,
      ReuseRejectReason& OutReason,
      const FrontendPCRebindPolicy* Policy = nullptr,
      uint64_t* OutSourceEntryPC = nullptr);
  // 100% fail-closed speculative BranchPage2 prefetch hint (Z3 W464):
  // returns true ONLY when QueryKey.HasPage2==false and QueryKey matches an
  // active cached HasPage2==true entry's exact P1 bytes, OptionKey, P1 auth,
  // and SnapshotLimitDowngradedFrom guards with non-wrapping Page2Base delta.
  // NEVER returns IR; caller MUST prefetch P2' and verify BOTH P1'+P2' via
  // normal TryReuseByContentBlindDifferentPCView before reusing.
  // When Policy==nullptr, defaults to PIE {true, false, false} for hinting.
  [[nodiscard]] bool PeekRequiredBranchPagePC(
      const ColdFrontendReuseKeyView& QueryKey,
      uint64_t& OutPage2BasePC,
      const FrontendPCRebindPolicy* Policy = nullptr) const noexcept;
  // Opt-in toggle to disable diff-PC indexing (rebindability analysis +
  // ContentIndex_ + Prefix4Index_ + RawPrefix*Bloom_) for same-PC-only sessions
  // (e.g. mode=3) so cold stores pay zero diff-PC overhead (Z3 W444).
  void SetEnableDiffPCIndex(bool Enable) noexcept { EnableDiffPCIndex_ = Enable; }
  [[nodiscard]] bool EnableDiffPCIndex() const noexcept { return EnableDiffPCIndex_; }
  // Opt-in toggle to index OP_WASMSYSCALL/OP_SYSCALL blocks under
  // kRebindMaskPieExact64Syscall for exact-64 MultiBlockJIT PIE sessions (Z3 W499).
  // Default false keeps all existing masks and negative traps strictly fail-closed.
  void SetEnablePieSyscallRebind(bool Enable) noexcept { EnablePieSyscallRebind_ = Enable; }
  [[nodiscard]] bool EnablePieSyscallRebind() const noexcept { return EnablePieSyscallRebind_; }
  [[nodiscard]] size_t ContentIndexTableSize() const noexcept { return ContentIndex_.size(); }
  [[nodiscard]] size_t PrefixIndexTableSize() const noexcept { return Prefix4Index_.size(); }
  [[nodiscard]] uint64_t BloomRefreshCount() const noexcept { return BloomRefreshCount_; }

  size_t InvalidateAll() noexcept;
  size_t InvalidateByPC(uint64_t PC) noexcept;
  size_t InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept;
  size_t InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept;
  size_t InvalidateSession(uint64_t SessionId) noexcept;

  // Opt-in zero-copy producer filter: when true, RecordDeclinedColdProbe
  // skips entries ineligible for 32->64 BudgetProof BEFORE any IR memcpy,
  // allocation, or LRU eviction (default false preserves all existing callers).
  void SetStoreOnlyBudgetProofEligible(bool Enabled) noexcept { StoreOnlyBudgetProofEligible_ = Enabled; }
  [[nodiscard]] bool StoreOnlyBudgetProofEligible() const noexcept { return StoreOnlyBudgetProofEligible_; }
  void SetMaxTotalBytes(size_t MaxBytes) noexcept { MaxTotalBytes_ = MaxBytes; }
  [[nodiscard]] size_t MaxTotalBytes() const noexcept { return MaxTotalBytes_; }
  void SetMaxSingleEntryBytes(size_t MaxBytes) noexcept { MaxSingleEntryBytes_ = MaxBytes; }
  [[nodiscard]] size_t MaxSingleEntryBytes() const noexcept { return MaxSingleEntryBytes_; }
  [[nodiscard]] size_t TotalStorageBytes() const noexcept { return TotalStorageBytes_; }

  // Cross-process portable batch export/import for validated same-PC frontend
  // snapshots (zero raw pointers, zero cross-PC relocation, full FNV64 checksum).
  // ImportBatch is atomic and strictly fail-closed: validates every header,
  // checksum, [Offset, Span] bound, IRListView geometry, WasPostRA, and
  // BudgetProof (including BranchHint::Call rejection) BEFORE mutating *this.
  static constexpr uint32_t kPortableBatchMagic = 0x52494643U;   // "CFIR"
  static constexpr uint32_t kPortableBatchVersion = 1U;
  static constexpr uint32_t kPortableEntryMagic = 0x45495243U;   // "CRIE"
  static constexpr uint32_t kPortableFlagZeroSkip = 1U << 0;     // Lossless 8-byte bitmask zero-skip.
  static constexpr uint32_t kPortableFlagLZ = 1U << 1;           // Lossless byte-oriented LZ77 (Z3 W451).
  static constexpr uint32_t kPortableFlagBlobPool = 1U << 2;     // Deduped guest-blob table + direct InMemLZ IR (Z3 W456).
  static constexpr uint32_t kPortableFlagBlobPoolLZ = 1U << 3;   // LZ77 BlobTable/Headers + canonical Huffman IR (Z3 W458).
  static constexpr uint32_t kPortableFlagParallelHash4 = 1U << 4; // 4-lane parallel multiply-xorshift checksum (Z3 W482).
  static constexpr uint32_t kMaxPortableBatchEntries = 16384U;

  [[nodiscard]] bool ExportBatch(std::vector<uint8_t>& OutBlob) const;
  // Incremental delta export: serializes only entries with InsertSeq > SinceSeq
  // (LRU -> MRU) reusing OutBlob capacity (0 allocs when capacity suffices).
  // Emits a valid empty CFIR header when 0 entries match and sets *OutMaxSeq.
  [[nodiscard]] bool ExportBatchSince(uint64_t SinceSeq,
                                      std::vector<uint8_t>& OutBlob,
                                      uint64_t* OutMaxSeq = nullptr) const;
  // Compressed delta export using lossless zero-dependency 8-byte zero-skip
  // encoding (kPortableFlagZeroSkip). ImportBatch/ImportBatchMerge decode
  // both raw (Flags==0) and compressed (Flags==kPortableFlagZeroSkip) seamlessly.
  [[nodiscard]] bool ExportBatchCompressedSince(uint64_t SinceSeq,
                                                std::vector<uint8_t>& OutBlob,
                                                uint64_t* OutMaxSeq = nullptr) const;
  // Fast zero-recompress delta export (kPortableFlagBlobPool): emits a single
  // deduplicated guest-blob table + direct pre-compressed InMemLZ IR bytes.
  [[nodiscard]] bool ExportBatchBlobPoolSince(uint64_t SinceSeq,
                                              std::vector<uint8_t>& OutBlob,
                                              uint64_t* OutMaxSeq = nullptr) const;
  // Compact BlobPool delta export (kPortableFlagBlobPoolLZ): LZ77-compresses
  // deduplicated guest-blob table and entry headers, and packs concatenated
  // InMemLZ IR streams with MIT-clean length-limited canonical Huffman (<=12-bit).
  [[nodiscard]] bool ExportBatchBlobPoolLZSince(uint64_t SinceSeq,
                                                std::vector<uint8_t>& OutBlob,
                                                uint64_t* OutMaxSeq = nullptr) const;
  // Bounded-latency cursor-based BlobPoolLZ chunk export (InsertSeq ascending,
  // safe under arbitrary LRU reordering — Z3 W462). MaxEntries==0 exports all.
  [[nodiscard]] bool ExportBatchBlobPoolLZChunk(uint64_t SinceSeq,
                                                size_t MaxEntries,
                                                std::vector<uint8_t>& OutBlob,
                                                uint64_t* OutNextSeq = nullptr,
                                                bool* OutHasMore = nullptr) const;
  [[nodiscard]] uint64_t CurrentInsertSeq() const noexcept {
    return (NextInsertSeq_ > 1ULL) ? (NextInsertSeq_ - 1ULL) : 0ULL;
  }
  [[nodiscard]] uint64_t GetCurrentInsertSeq() const noexcept {
    return CurrentInsertSeq();
  }
  // Incremental delta export using the exact existing BlobPoolLZ wire format
  // (emits only live slots with InsertSeq > SinceSeq; zero decoder bump — Z3 W472).
  [[nodiscard]] bool ExportDeltaBlobPoolLZ(uint64_t SinceSeq,
                                           std::vector<uint8_t>& OutBlob,
                                           uint64_t* OutMaxSeq = nullptr) const {
    return ExportBatchBlobPoolLZSince(SinceSeq, OutBlob, OutMaxSeq);
  }
  [[nodiscard]] bool ImportBatch(const uint8_t* Data,
                                 size_t Size,
                                 size_t* OutImportedCount = nullptr,
                                 uint64_t OverrideSessionId = 0ULL);
  [[nodiscard]] bool ImportBatch(const std::vector<uint8_t>& Blob,
                                 size_t* OutImportedCount = nullptr,
                                 uint64_t OverrideSessionId = 0ULL);
  // Non-destructive atomic merge into an already-warm session (preserves live
  // entries, deduplicates identical keys, enforces byte-budget + second-chance
  // LRU, and leaves *this completely untouched on any validation failure).
  [[nodiscard]] bool ImportBatchMerge(const uint8_t* Data,
                                      size_t Size,
                                      size_t* OutMergedCount = nullptr,
                                      uint64_t OverrideSessionId = 0ULL);

  [[nodiscard]] const ColdProbeFallbackStats& SessionStats() const noexcept { return SessionStats_; }
  [[nodiscard]] const ColdFrontendReuseStats& CacheStats() const noexcept { return CacheStats_; }
  // Inline O(1) 3-instruction pre-filter so callers skip ALL key construction,
  // GuestBytes copy, and hashing on non-reused JIT compiles (never false-negative).
  [[nodiscard]] bool MayContainEntryPC(uint64_t EntryPC) const noexcept {
    if (ActiveCount_ == 0U) {
      return false;
    }
    const uint32_t B1 = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
    const uint32_t B2 = ColdFrontendReuseCache::GuestPCBloomBit2(EntryPC);
    return ((PcBloom_[B1 >> 6] >> (B1 & 63U)) & 1ULL) != 0ULL &&
           ((PcBloom_[B2 >> 6] >> (B2 & 63U)) & 1ULL) != 0ULL;
  }
  // O(1) zero-hash PC and 4 KiB page filters (never false-negative).
  [[nodiscard]] bool HasEntryForGuestPC(uint64_t EntryPC) const noexcept {
    return MayContainEntryPC(EntryPC);
  }
  // Inline O(1) mode-independent tiered pre-filter (Prefix16 16K 2-bit /
  // Prefix8 / Prefix4 / Short gated by ActiveLenClasses_): zero KeyView, zero
  // allocs, never false-negative. Eliminates endbr64 / push rbp prologue
  // collisions and stays unsaturated across 1024-2048-fn sets (Z3 W447).
  [[nodiscard]] bool MayContainContentPrefix(const uint8_t* Bytes, size_t Avail) const noexcept {
    if (ActiveCount_ == 0U || ActiveLenClasses_ == 0U || Bytes == nullptr || Avail == 0U) {
      return false;
    }
    if ((ActiveLenClasses_ & (1U << 3)) != 0U && Avail >= 16U) {
      if (Bloom16KTest(RawPrefix16Bloom_, RawTierHash(Bytes, 16U))) {
        return true;
      }
    }
    if ((ActiveLenClasses_ & (1U << 2)) != 0U && Avail >= 8U) {
      const uint32_t B = RawTierBloomBit(Bytes, 8U);
      if (((RawPrefix8Bloom_[B >> 6] >> (B & 63U)) & 1ULL) != 0ULL) {
        return true;
      }
    }
    if ((ActiveLenClasses_ & (1U << 1)) != 0U && Avail >= 4U) {
      const uint32_t B = RawTierBloomBit(Bytes, 4U);
      if (((RawPrefix4Bloom_[B >> 6] >> (B & 63U)) & 1ULL) != 0ULL) {
        return true;
      }
    }
    if ((ActiveLenClasses_ & (1U << 0)) != 0U) {
      const uint8_t B0 = Bytes[0];
      return ((ShortFirstByteMask_[B0 >> 6] >> (B0 & 63U)) & 1ULL) != 0ULL;
    }
    return false;
  }
  [[nodiscard]] bool MayContainContentPrefix4(const uint8_t* Bytes, size_t Avail) const noexcept {
    return MayContainContentPrefix(Bytes, Avail);
  }
  [[nodiscard]] bool HasEntryOnPage(uint64_t Address) const noexcept;
  [[nodiscard]] size_t IndexTableSize() const noexcept { return PcIndex_.size(); }
  [[nodiscard]] size_t Size() const noexcept { return ActiveCount_; }
  [[nodiscard]] size_t SlotStorageSize() const noexcept { return Slots_.size(); }
  [[nodiscard]] size_t Capacity() const noexcept { return MaxEntries_; }
  void SetEnableInMemoryLZ(bool Enable) noexcept { EnableInMemoryLZ_ = Enable; }
  [[nodiscard]] bool IsInMemoryLZEnabled() const noexcept { return EnableInMemoryLZ_; }
  // Adaptive in-memory LZ77 thresholds (default: MinRawBytes=0, MaxCompPct=85):
  // skips compressing tiny (<MinRawBytes) or low-gain (>MaxCompPct%) IRs so they
  // bypass LZ77 decode on every hit while keeping high memory/wire ratios (Z3 W472).
  void SetInMemoryLZThresholds(size_t MinRawBytes, uint8_t MaxCompPct) noexcept {
    MinLZRawBytes_ = MinRawBytes;
    MaxLZCompPct_ = (MaxCompPct > 100U) ? 100U : MaxCompPct;
  }
  // Opt-in wire-export compression mode for raw cold-miss producers (Z3 W477).
  // All 3 modes emit the EXACT SAME BlobPoolLZ wire format (zero decoder changes):
  //   MaxRatio (default): 2-way+lazy LZ77 + 4-way canonical Huffman (3.57x ratio).
  //   FastLZ:             1-way greedy LZ77 + 4-way canonical Huffman (3x-4x faster export).
  //   HuffmanOnly:        skip LZ77 on raw IR slots (4-way canonical Huffman only, fastest compressed).
  //   RawFast:            skip LZ77 & Huffman on raw IR slots (same-host in-RAM exec transfer, IRMode=0).
  enum class ExportWireMode : uint8_t { MaxRatio = 0, FastLZ = 1, HuffmanOnly = 2, RawFast = 3 };
  void SetExportWireMode(ExportWireMode Mode) noexcept { ExportWireMode_ = Mode; }
  [[nodiscard]] ExportWireMode GetExportWireMode() const noexcept { return ExportWireMode_; }
  // Opt-in (default false) 4-lane parallel checksum for MaxRatio/FastLZ BlobPoolLZ exports.
  // RawFast and HuffmanOnly enable kPortableFlagParallelHash4 automatically (Z3 W482).
  void SetEnableParallelChecksum(bool Enable) noexcept { EnableParallelChecksum_ = Enable; }
  [[nodiscard]] bool GetEnableParallelChecksum() const noexcept { return EnableParallelChecksum_; }
  // Fast MIT-clean 64-bit word-wide internal prefix hash (in-RAM index & bloom ONLY;
  // NEVER used for wire checksums — Z3 W489). Shared by RawTierHash and HashPrefixBytes64.
  [[nodiscard]] static uint64_t FastPrefixHash64(const uint8_t* Bytes, size_t Len) noexcept {
    constexpr uint64_t kMulA = 0x9e3779b97f4a7c55ULL;
    constexpr uint64_t kMulB = 0xbf58476d1ce4e5b9ULL;
    if (Len == 16U) {
      uint64_t Lo = 0ULL, Hi = 0ULL;
      std::memcpy(&Lo, Bytes, 8U);
      std::memcpy(&Hi, Bytes + 8U, 8U);
      uint64_t H = (Lo ^ (Hi * kMulB)) + 0x9e3779b97f4a7c15ULL;
      H ^= H >> 30;
      H *= kMulA;
      H ^= H >> 27;
      return H;
    }
    if (Len == 8U) {
      uint64_t W = 0ULL;
      std::memcpy(&W, Bytes, 8U);
      uint64_t H = W + 0x517cc1b727220a95ULL;
      H ^= H >> 30;
      H *= kMulA;
      H ^= H >> 27;
      return H;
    }
    if (Len == 4U) {
      uint32_t W = 0U;
      std::memcpy(&W, Bytes, 4U);
      uint64_t H = static_cast<uint64_t>(W) + 0x94d049bb133111ebULL;
      H ^= H >> 30;
      H *= kMulA;
      H ^= H >> 27;
      return H;
    }
    uint64_t H = 0xcbf29ce484222325ULL;
    for (size_t I = 0U; I < Len; ++I) {
      H ^= static_cast<uint64_t>(Bytes[I]);
      H *= 0x100000001b3ULL;
    }
    return H;
  }
  // Opt-in (default false) per-phase timing breakdown for TryReuseByContentBlindDifferentPCView (Z3 W487).
  void SetEnableRebindAudit(bool Enable) noexcept { EnableRebindAudit_ = Enable; }
  [[nodiscard]] bool GetEnableRebindAudit() const noexcept { return EnableRebindAudit_; }
  [[nodiscard]] RebindSplitAudit GetLastRebindSplitAudit() const noexcept { return LastRebindAudit_; }
  // Toggle scan-resistant second-chance eviction (default true; false = strict plain LRU for A/B audits, Z3 W484).
  void SetScanResistantEviction(bool Enable) noexcept { ScanResistantEviction_ = Enable; }
  [[nodiscard]] bool GetScanResistantEviction() const noexcept { return ScanResistantEviction_; }
  // Opt-in (default 0 / OFF) bounded decoded-entry LRU cache for InMemLZ hot hits (Z3 W460).
  void SetHotDecodedCapacity(size_t MaxEntries);
  [[nodiscard]] size_t GetHotDecodedCapacity() const noexcept { return HotDecodedCap_; }
  void GetHotTierStats(size_t& OutEntries, size_t& OutBytes,
                       size_t& OutHits, size_t& OutMisses) const noexcept {
    OutEntries = HotActiveCount_;
    OutBytes = HotBytes_;
    OutHits = HotHits_;
    OutMisses = HotMisses_;
  }
  void GetStorageBreakdown(size_t& OutGuestBytes, size_t& OutIRRawBytes,
                           size_t& OutIRStoredBytes, size_t& OutLZCount) const noexcept;
  [[nodiscard]] ReuseVsInstallSummary GetReuseVsInstallSummary() const noexcept {
    ReuseVsInstallSummary R {};
    R.SamePCHits = SessionStats_.ConsumerHits;
    R.DiffPCHits = SessionStats_.DiffPCHits;
    R.ContentOrOptionMisses = SessionStats_.ConsumerMisses +
                              SessionStats_.ConsumerRejects +
                              SessionStats_.DiffPCMisses;
    R.RebindDeclines = SessionStats_.DiffPCRejects;
    R.LookupAttempts = R.SamePCHits + R.DiffPCHits + R.ContentOrOptionMisses +
                       R.RebindDeclines;
    return R;
  }
  [[nodiscard]] DiffPCCollisionAudit GetDiffPCCollisionAudit() const;
  [[nodiscard]] ImportSplitAudit GetLastImportSplitAudit() const noexcept { return LastImportAudit_; }
  [[nodiscard]] ExportSplitAudit GetLastExportSplitAudit() const noexcept { return LastExportAudit_; }
  void GetGuestBlobPoolStats(size_t& OutLiveBlobs, size_t& OutLiveBytes,
                             size_t& OutSlotCount) const noexcept;
  // Strict internal invariant check for leak audits & stress fuzzing (Z3 W462).
  [[nodiscard]] bool VerifyInternalInvariants() const noexcept;

private:
  static constexpr uint32_t kInvalidSlotIdx = 0xFFFFFFFFU;
  struct DirectSlot {
    ColdFrontendReuseKey Key {};
    ColdFrontendArtifact MetaView {}; // Metadata only (Payload stays empty).
    CapturedIRListSnapshot Snapshot {};
  };
  struct SlotNode {
    uint32_t Prev {kInvalidSlotIdx};
    uint32_t Next {kInvalidSlotIdx};
    bool Active {false};
    uint8_t ReuseToken {0}; // Saturating second-chance token (0 for one-shot stores).
    bool Page1SpanSliced {false};
    bool Page2SpanSliced {false};
    bool PCRebindable {false};
    bool PCRebindablePIE {false};
    uint32_t Page1SpanOffset {0};
    uint32_t Page2SpanOffset {0};
    uint64_t InsertSeq {0};
    uint64_t BytesHash {0};
    uint64_t Page2BytesHash {0};
    uint64_t ContentHash {0};
    uint64_t Prefix4Hash {0};
    uint64_t RawPrefixHash {0}; // Cached raw tier prefix hash (eliminates double-hash on Store/Rebuild, Z3 W444).
    uint32_t Prefix4Bytes {0};
    uint32_t InMemLZBytes {0}; // Nonzero iff IRData||IRList stored LZ77-compressed right after P1|P2 (Z3 W455).
    uint32_t P1PoolIdx {kInvalidSlotIdx}; // Deduplicated shared P1 guest page index (Z3 W455).
    uint32_t P2PoolIdx {kInvalidSlotIdx}; // Deduplicated shared P2 guest page index (Z3 W455).
    uint32_t SlabIdx {kInvalidSlotIdx};   // Refcounted raw-import aligned slab index (Z3 W483).
    mutable uint32_t HotIdx {kInvalidSlotIdx}; // O(1) link to bounded HotTier decoded LRU slot (Z3 W460).
    uint8_t EntryByteLen {0}; // min(PostBytes, 16) for tiered blind lookup.
    uint8_t PrefixTier {0};   // 0=1..3B, 1=4..7B, 2=8..15B, 3=>=16B
    uint8_t FirstByte {0};
    DirectSlot Data {};
  };
  static constexpr uint32_t kMaxEvictScan = 4U;
  static constexpr uint32_t kMaxScanResistantSteps = 512U;
  static constexpr uint8_t kMaxReuseToken = 4U;

  void RecordReject(ReuseRejectReason Reason) noexcept;
  void SetPcBloomBit(uint64_t EntryPC) noexcept;
  void SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept;
  void SetPageBloomForKey(const ColdFrontendReuseKey& Key) noexcept;
  [[nodiscard]] bool PageRangeMayHit(uint64_t Base, uint64_t Size) const noexcept;
  void RebuildFilters() noexcept;
  void RefreshAllBlooms() noexcept;
  void RebuildIndex() noexcept;
  void EnsureIndexCapacity();
  void ReserveIndexCapacityForBatch(size_t AddEntries);
  void IndexInsert(uint32_t SlotIdx) noexcept;
  void IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept;
  void ContentIndexInsert(uint32_t SlotIdx) noexcept;
  void ContentIndexErase(uint32_t SlotIdx, uint64_t OldContentHash) noexcept;
  void Prefix4IndexInsert(uint32_t SlotIdx) noexcept;
  void Prefix4IndexErase(uint32_t SlotIdx, uint64_t OldPrefix4Hash) noexcept;
  void RebuildPrefixFilters() noexcept;
  void UnlinkActive(uint32_t Idx) noexcept;
  void PushFrontActive(uint32_t Idx) noexcept;
  void MoveToFront(uint32_t Idx) noexcept;
  uint32_t SelectEvictionVictim(uint32_t ExcludeIdx = kInvalidSlotIdx) noexcept;
  void ClearAndRecycleNoRebuild(uint32_t Idx) noexcept;
  void ClearAndRecycle(uint32_t Idx, uint64_t OldEntryPC) noexcept;
  uint32_t FindBestCandidate(const ColdFrontendReuseKeyView& Query,
                             ReuseRejectReason& OutReason,
                             bool AllowCommonFrontend) const noexcept;
  [[nodiscard]] bool RecordExactFrontendViewImpl(const ColdFrontendReuseKeyView& Key,
                                                 const FEXCore::IR::IRListView& IRView,
                                                 const ColdFrontendSnapshotMeta& Meta,
                                                 bool IsExactStore);
  [[nodiscard]] bool TryConsumeImpl(const ColdFrontendReuseKeyView& QueryKey,
                                    bool AllowCommonFrontend,
                                    CapturedIRListSnapshot& OutSnapshot,
                                    ColdFrontendSnapshotMeta& OutMeta,
                                    ReuseRejectReason& OutReason);
  [[nodiscard]] bool CompressRawIRIntoScratch(const uint8_t* DataPtr,
                                              size_t DataSize,
                                              const uint8_t* ListPtr,
                                              size_t ListSize,
                                              size_t& OutCompLen) const noexcept;
  [[nodiscard]] bool DecompressSlotIRToScratch(const SlotNode& Node,
                                               const uint8_t*& OutData,
                                               const uint8_t*& OutList) const noexcept;
  [[nodiscard]] bool RebindSlotToPCInto(uint32_t SlotIdx,
                                        const SlotNode& Node,
                                        uint64_t TargetEntryPC,
                                        const FrontendPCRebindPolicy& Policy,
                                        CapturedIRListSnapshot& OutRebound,
                                        RebindSplitAudit* OutAudit = nullptr) const noexcept;
  void EvictHotForSlot(uint32_t SlotIdx) noexcept;
  void HotMoveToFront(uint32_t HIdx) const noexcept;
  void HotPromoteDecoded(uint32_t SlotIdx, const SlotNode& Node,
                         const uint8_t* DataPtr, size_t DataSize,
                         const uint8_t* ListPtr, size_t ListSize) const noexcept;
  uint32_t AcquireGuestBlob(const uint8_t* Ptr, size_t Len, uint64_t Hash);
  void ReleaseGuestBlob(uint32_t& Idx) noexcept;
  void ReleaseImportSlab(uint32_t& Idx) noexcept;
  [[nodiscard]] const uint8_t* SlotP1Ptr(const SlotNode& N) const noexcept;
  [[nodiscard]] const uint8_t* SlotP2Ptr(const SlotNode& N) const noexcept;
  [[nodiscard]] bool ImportBatchBlobPool(uint32_t EntryCount,
                                         const uint8_t* PayloadData,
                                         size_t PayloadSize,
                                         size_t* OutImportedCount,
                                         uint64_t OverrideSessionId);
  [[nodiscard]] bool ImportBatchBlobPoolCore(uint32_t EntryCount,
                                             uint32_t BlobCount,
                                             const uint8_t* BlobData,
                                             size_t BlobSize,
                                             const uint8_t* HdrData,
                                             size_t HdrSize,
                                             const uint8_t* IRData,
                                             size_t IRSize,
                                             bool InlineIR,
                                             size_t* OutImportedCount,
                                             uint64_t OverrideSessionId,
                                             const uint64_t* DeferredP4Checksum = nullptr,
                                             const uint8_t* RawPayloadData = nullptr,
                                             size_t RawPayloadSize = 0U,
                                             size_t RawPrefixBytes = 0U);
  [[nodiscard]] bool ImportBatchBlobPoolLZ(uint32_t EntryCount,
                                           const uint8_t* PayloadData,
                                           size_t PayloadSize,
                                           size_t* OutImportedCount,
                                           uint64_t OverrideSessionId,
                                           const uint64_t* DeferredP4Checksum = nullptr);

  size_t MaxEntries_ {ColdFrontendReuseCache::kDefaultMaxEntries};
  size_t MaxTotalBytes_ {ColdFrontendReuseCache::kDefaultMaxTotalBytes};
  size_t MaxSingleEntryBytes_ {ColdFrontendReuseCache::kDefaultMaxSingleEntryBytes};
  size_t TotalStorageBytes_ {0};
  bool StoreOnlyBudgetProofEligible_ {false};
  static constexpr uint32_t kBloom16KWords = 256U;
  static constexpr uint32_t kBloom16KMask = 16383U;
  static constexpr uint64_t MixBloom16K64(uint64_t H) noexcept {
    H ^= H >> 30;
    H *= 0xbf58476d1ce4e5b9ULL;
    H ^= H >> 27;
    H *= 0x94d049bb133111ebULL;
    H ^= H >> 31;
    return H;
  }
  static constexpr void Bloom16KSet(uint64_t (&Bloom)[kBloom16KWords], uint64_t Hash) noexcept {
    const uint64_t M = MixBloom16K64(Hash);
    const uint32_t B1 = static_cast<uint32_t>(M & kBloom16KMask);
    const uint32_t B2 = static_cast<uint32_t>((M >> 14) & kBloom16KMask);
    Bloom[B1 >> 6] |= (1ULL << (B1 & 63U));
    Bloom[B2 >> 6] |= (1ULL << (B2 & 63U));
  }
  [[nodiscard]] static constexpr bool Bloom16KTest(const uint64_t (&Bloom)[kBloom16KWords],
                                                   uint64_t Hash) noexcept {
    const uint64_t M = MixBloom16K64(Hash);
    const uint32_t B1 = static_cast<uint32_t>(M & kBloom16KMask);
    const uint32_t B2 = static_cast<uint32_t>((M >> 14) & kBloom16KMask);
    return ((Bloom[B1 >> 6] >> (B1 & 63U)) & 1ULL) != 0ULL &&
           ((Bloom[B2 >> 6] >> (B2 & 63U)) & 1ULL) != 0ULL;
  }
  static uint64_t RawTierHash(const uint8_t* Bytes, size_t Len) noexcept {
    return FastPrefixHash64(Bytes, Len);
  }
  static uint32_t RawTierBloomBit(const uint8_t* Bytes, size_t Len) noexcept {
    return static_cast<uint32_t>((FastPrefixHash64(Bytes, Len) >> 52) & 4095U);
  }
  uint64_t PcBloom_[ColdFrontendReuseCache::kPcBloomWords] {}; // 16384-bit (2 KiB) PC bloom filter.
  uint64_t PageBloom_[4] {};                                   // 256-bit 4 KiB page bloom filter.
  uint64_t Prefix4Bloom_[kBloom16KWords] {};                   // 16384-bit (2 KiB) mode-mixed tiered prefix bloom.
  uint64_t RawPrefix16Bloom_[kBloom16KWords] {};               // 16384-bit (2 KiB) inline 16-byte prefix pre-filter.
  uint64_t RawPrefix8Bloom_[64] {};                            // 4096-bit inline 8-byte prefix pre-filter.
  uint64_t RawPrefix4Bloom_[64] {};                            // 4096-bit inline 4-byte prefix pre-filter.
  uint64_t Page2Prefix4Bloom_[64] {};                          // 4096-bit inline HasPage2 4-byte prefix pre-filter (Z3 W466).
  uint64_t ShortFirstByteMask_[4] {}; // 256-bit first-byte filter for 1..3B entries.
  uint32_t ShortRebindableCount_ {0};
  uint32_t HasPage2Count_ {0};        // Live active HasPage2==true rebindable count (Z3 W466).
  uint32_t TierCounts_[4] {};
  uint8_t ActiveLenClasses_ {0};     // bit 0=short, 1=P4, 2=P8, 3=P16.
  uint8_t Page2ActiveLenClasses_ {0}; // HasPage2-only tier bitmask (Z3 W466).
  bool PageBloomSaturated_ {false};
  bool EnableDiffPCIndex_ {true};
  bool EnablePieSyscallRebind_ {false};
  bool EnableInMemoryLZ_ {false};
  size_t MinLZRawBytes_ {0};
  uint8_t MaxLZCompPct_ {85};
  ExportWireMode ExportWireMode_ {ExportWireMode::MaxRatio};
  bool EnableParallelChecksum_ {false};
  bool ScanResistantEviction_ {true};
  bool EnableRebindAudit_ {false};
  mutable ImportSplitAudit LastImportAudit_ {};
  mutable ExportSplitAudit LastExportAudit_ {};
  mutable RebindSplitAudit LastRebindAudit_ {};
  mutable std::unique_ptr<uint8_t[]> InMemLZScratch_ {};
  mutable size_t InMemLZScratchCap_ {0};
  mutable std::unique_ptr<uint8_t[]> InMemLZRawScratch_ {};
  mutable size_t InMemLZRawScratchCap_ {0};
  mutable std::unique_ptr<uint8_t[]> InMemLZCompScratch_ {};
  mutable size_t InMemLZCompScratchCap_ {0};
  struct GuestBlobEntry {
    uint64_t Hash {0};
    uint32_t Len {0};
    uint32_t RefCount {0};
    std::unique_ptr<uint8_t[]> Bytes {};
  };
  std::vector<GuestBlobEntry> GuestBlobPool_ {};
  std::vector<uint32_t> GuestBlobFree_ {};
  size_t GuestBlobPoolBytes_ {0};
  struct ImportSlab {
    CapturedIRListSnapshot::AlignedBuffer Buf {};
    size_t Bytes {0};
    uint32_t RefCount {0};
  };
  std::vector<ImportSlab> ImportSlabs_ {};
  std::vector<uint32_t> ImportSlabFree_ {};
  size_t ImportSlabBytes_ {0};
  size_t EvictsSinceBloomRefresh_ {0};
  uint64_t BloomRefreshCount_ {0};
  std::vector<SlotNode> Slots_ {};   // Flat intrusive LRU (zero per-entry node heap allocs).
  std::vector<uint32_t> PcIndex_ {}; // Flat power-of-2 open-addressed EntryPC index.
  std::vector<uint32_t> ContentIndex_ {}; // Secondary (BytesHash+Span+Mode) index for PC-rebindable entries.
  struct PrefixBucket {
    uint32_t SlotIdx {kInvalidSlotIdx};
    uint32_t Tag {0}; // (Tier << 30) | (Prefix4Hash >> 34) — inline tag avoids scattered Slot chases (Z3 W490).
  };
  static constexpr uint32_t PackPrefixTag(uint8_t Tier, uint64_t Hash) noexcept {
    return (static_cast<uint32_t>(Tier & 3U) << 30) | static_cast<uint32_t>(Hash >> 34);
  }
  std::vector<PrefixBucket> Prefix4Index_ {}; // Secondary O(1) tagged prefix index for blind diff-PC lookup.
  uint32_t Head_ {kInvalidSlotIdx};  // MRU
  uint32_t Tail_ {kInvalidSlotIdx};  // LRU
  uint32_t FreeHead_ {kInvalidSlotIdx};
  uint32_t LastDeclinedSlotIdx_ {kInvalidSlotIdx}; // O(1) immediate producer->consumer handoff (Z2 W513).
  size_t ActiveCount_ {0};
  uint64_t NextInsertSeq_ {1ULL};
  ColdFrontendReuseStats CacheStats_ {};
  struct HotDecodedSlot {
    uint32_t Prev {kInvalidSlotIdx};
    uint32_t Next {kInvalidSlotIdx};
    uint32_t OwnerSlotIdx {kInvalidSlotIdx};
    CapturedIRListSnapshot::AlignedBuffer Data {};
    size_t DataCap {0};
    CapturedIRListSnapshot::AlignedBuffer ListData {};
    size_t ListCap {0};
    size_t DataSize {0};
    size_t ListSize {0};
  };
  size_t HotDecodedCap_ {0};
  mutable std::vector<HotDecodedSlot> HotSlots_ {};
  mutable uint32_t HotHead_ {kInvalidSlotIdx};
  mutable uint32_t HotTail_ {kInvalidSlotIdx};
  mutable uint32_t HotFree_ {kInvalidSlotIdx};
  mutable size_t HotActiveCount_ {0};
  mutable size_t HotBytes_ {0};
  mutable size_t HotHits_ {0};
  mutable size_t HotMisses_ {0};
  // Per-session decoded scratch for LookupReusableSnapshotView / *RepeatableView
  // when a matching slot is stored compressed (InMemLZBytes > 0U — Z3 W469).
  mutable CapturedIRListSnapshot RepeatableLZScratch_ {};
  // Reusable scratch table for O(1) batch blob interning (Z3 W470).
  mutable std::vector<uint32_t> BlobHTScratch_ {};
  mutable std::vector<uint32_t> LocalPoolScratch_ {};
  mutable std::vector<uint8_t> Pass1MasksScratch_ {};
  // Reusable uninitialized scratch buffers for ExportBatchBlobPoolLZChunk
  // (avoids glibc mmap/munmap churn on 14MB exports — Z3 W471).
  mutable std::unique_ptr<uint8_t[]> ExportBlobRawScratch_ {};
  mutable size_t ExportBlobRawCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ExportBlobCompScratch_ {};
  mutable size_t ExportBlobCompCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ExportHdrRawScratch_ {};
  mutable size_t ExportHdrRawCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ExportHdrCompScratch_ {};
  mutable size_t ExportHdrCompCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ExportIRRawScratch_ {};
  mutable size_t ExportIRRawCap_ {0};
  mutable std::vector<uint32_t> ExportPoolToWireScratch_ {};
  mutable std::vector<uint64_t> ExportRawBlobHTScratch_ {}; // (HashHi32 << 32) | BlobId (Z3 W490).
  mutable std::unique_ptr<uint32_t[]> ExportHuffEnc2Scratch_ {};
  // Reusable import decompression buffers (eliminates mmap/munmap + minor page faults — Z3 W479).
  mutable std::unique_ptr<uint8_t[]> ImportBlobRawScratch_ {};
  mutable size_t ImportBlobRawCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ImportHdrRawScratch_ {};
  mutable size_t ImportHdrRawCap_ {0};
  mutable std::unique_ptr<uint8_t[]> ImportIRDecompScratch_ {};
  mutable size_t ImportIRDecompCap_ {0};
  mutable double LastImportChecksumMs_ {0.0};
  ColdProbeFallbackStats SessionStats_ {};
};

// Standalone same-PC/same-bytes/same-epoch/same-RO immutable CIR3/CIR4 payload
// cache with portable CCIR v1 cross-process export/import (zero cross-PC
// relocation, strictly opaque payload bytes).
struct ColdCIRPayloadKeyView {
  uint64_t EntryPC {0};
  uint64_t BasePC {0};
  uint32_t RegionCodeSize {0};
  uint32_t Page1Offset {0};
  uint32_t Page1SpanBytes {0}; // 0 => full GuestBytesSize
  const uint8_t* GuestBytesPtr {nullptr};
  size_t GuestBytesSize {0};
  bool HasPage2 {false};
  uint64_t Page2Base {0};
  uint32_t Page2Size {0};
  uint32_t Page2Offset {0};
  uint32_t Page2SpanBytes {0}; // 0 => full Page2BytesSize
  const uint8_t* Page2BytesPtr {nullptr};
  size_t Page2BytesSize {0};
  uint64_t CodePageEpoch {0};
  bool ReadOnlyMemory {false};
  uint32_t ModeFlags {0};
  uint64_t SessionId {0};
};

struct ColdCIRPayloadStats {
  uint64_t Hits {0};
  uint64_t Misses {0};
  uint64_t Stores {0};
  uint64_t Evictions {0};
  uint64_t Invalidations {0};
  uint64_t ExportedEntries {0};
  uint64_t ImportedEntries {0};
  uint64_t SecondChancePromotions {0};
};

struct ColdCIRPayloadMeta {
  uint32_t MarkerFlags {0};
  uint32_t GuestInstCount {0};
  uint32_t DecodedSpanBytes {0};
};

class ColdCIRPayloadCache {
public:
  static constexpr size_t kDefaultMaxEntries = 2048U;
  static constexpr size_t kDefaultMaxTotalBytes = 4U * 1024U * 1024U;
  static constexpr size_t kDefaultMaxSingleEntryBytes = 256U * 1024U;
  static constexpr uint32_t kBatchMagic = 0x52494343U;   // "CCIR"
  static constexpr uint32_t kBatchVersion = 1U;
  static constexpr uint32_t kEntryMagic = 0x45494343U;   // "CCIE"
  static constexpr uint32_t kMaxBatchEntries = 16384U;

  explicit ColdCIRPayloadCache(size_t MaxEntries = kDefaultMaxEntries,
                               size_t MaxTotalBytes = kDefaultMaxTotalBytes) noexcept;

  [[nodiscard]] bool Store(const ColdCIRPayloadKeyView& Key,
                           const uint8_t* PayloadPtr,
                           size_t PayloadSize,
                           uint32_t MarkerFlags = 0U,
                           uint32_t GuestInstCount = 0U,
                           uint32_t DecodedSpanBytes = 0U);
  // Zero-copy lookup returning a non-owning pointer valid until next mutating call.
  [[nodiscard]] bool Lookup(const ColdCIRPayloadKeyView& Key,
                            const uint8_t*& OutPayloadPtr,
                            size_t& OutPayloadSize,
                            ColdCIRPayloadMeta* OutMeta = nullptr) noexcept;

  size_t InvalidateAll() noexcept;
  size_t InvalidatePage(uint64_t PageBase) noexcept;

  [[nodiscard]] bool ExportBatchSince(uint64_t SinceSeq,
                                      std::vector<uint8_t>& OutBlob,
                                      uint64_t* OutMaxSeq = nullptr) const;
  [[nodiscard]] bool ImportBatch(const uint8_t* Data,
                                 size_t Size,
                                 size_t* OutImportedCount = nullptr,
                                 uint64_t OverrideSessionId = 0ULL);
  [[nodiscard]] bool ImportBatchMerge(const uint8_t* Data,
                                      size_t Size,
                                      size_t* OutMergedCount = nullptr,
                                      uint64_t OverrideSessionId = 0ULL);

  [[nodiscard]] bool MayContainEntryPC(uint64_t EntryPC) const noexcept {
    if (ActiveCount_ == 0U) {
      return false;
    }
    const uint32_t B1 = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
    const uint32_t B2 = ColdFrontendReuseCache::GuestPCBloomBit2(EntryPC);
    return ((PcBloom_[B1 >> 6] >> (B1 & 63U)) & 1ULL) != 0ULL &&
           ((PcBloom_[B2 >> 6] >> (B2 & 63U)) & 1ULL) != 0ULL;
  }
  void SetMaxTotalBytes(size_t MaxBytes) noexcept { MaxTotalBytes_ = MaxBytes; }
  void SetMaxSingleEntryBytes(size_t MaxBytes) noexcept { MaxSingleEntryBytes_ = MaxBytes; }
  [[nodiscard]] size_t MaxTotalBytes() const noexcept { return MaxTotalBytes_; }
  [[nodiscard]] size_t MaxSingleEntryBytes() const noexcept { return MaxSingleEntryBytes_; }
  [[nodiscard]] size_t TotalStorageBytes() const noexcept { return TotalStorageBytes_; }
  [[nodiscard]] size_t Size() const noexcept { return ActiveCount_; }
  [[nodiscard]] uint64_t CurrentInsertSeq() const noexcept {
    return (NextInsertSeq_ > 1ULL) ? (NextInsertSeq_ - 1ULL) : 0ULL;
  }
  [[nodiscard]] const ColdCIRPayloadStats& Stats() const noexcept { return Stats_; }

private:
  static constexpr uint32_t kInvalidSlotIdx = 0xFFFFFFFFU;
  static constexpr uint32_t kMaxEvictScan = 4U;
  static constexpr uint32_t kMaxScanResistantSteps = 512U;
  static constexpr uint8_t kMaxReuseToken = 4U;

  struct SlotNode {
    uint32_t Prev {kInvalidSlotIdx};
    uint32_t Next {kInvalidSlotIdx};
    bool Active {false};
    uint8_t ReuseToken {0};
    bool HasPage2 {false};
    bool ReadOnlyMemory {false};
    uint64_t EntryPC {0};
    uint64_t BasePC {0};
    uint32_t RegionCodeSize {0};
    uint32_t Page1Offset {0};
    uint32_t Page1SpanBytes {0};
    uint64_t Page2Base {0};
    uint32_t Page2Size {0};
    uint32_t Page2Offset {0};
    uint32_t Page2SpanBytes {0};
    uint64_t CodePageEpoch {0};
    uint32_t ModeFlags {0};
    uint64_t SessionId {0};
    uint32_t PayloadSize {0};
    uint32_t MarkerFlags {0};
    uint32_t GuestInstCount {0};
    uint32_t DecodedSpanBytes {0};
    uint64_t P1Hash {0};
    uint64_t P2Hash {0};
    uint64_t PayloadHash {0};
    uint64_t InsertSeq {0};
    std::vector<uint8_t> Storage {}; // [Page1Span | Page2Span | Payload]
  };

  void SetPcBloomBit(uint64_t EntryPC) noexcept;
  void SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept;
  void SetPageBloomForSlot(const SlotNode& N) noexcept;
  [[nodiscard]] bool PageMayHit(uint64_t PageBase) const noexcept;
  void RebuildFilters() noexcept;
  void RebuildIndex() noexcept;
  void EnsureIndexCapacity();
  void IndexInsert(uint32_t SlotIdx) noexcept;
  void IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept;
  void UnlinkActive(uint32_t Idx) noexcept;
  void PushFrontActive(uint32_t Idx) noexcept;
  void MoveToFront(uint32_t Idx) noexcept;
  uint32_t SelectEvictionVictim(uint32_t ExcludeIdx = kInvalidSlotIdx) noexcept;
  void ClearAndRecycleNoRebuild(uint32_t Idx) noexcept;

  size_t MaxEntries_ {kDefaultMaxEntries};
  size_t MaxTotalBytes_ {kDefaultMaxTotalBytes};
  size_t MaxSingleEntryBytes_ {kDefaultMaxSingleEntryBytes};
  size_t TotalStorageBytes_ {0};
  uint64_t PcBloom_[ColdFrontendReuseCache::kPcBloomWords] {};
  uint64_t PageBloom_[4] {};
  bool PageBloomSaturated_ {false};
  std::vector<SlotNode> Slots_ {};
  std::vector<uint32_t> PcIndex_ {};
  uint32_t Head_ {kInvalidSlotIdx};
  uint32_t Tail_ {kInvalidSlotIdx};
  uint32_t FreeHead_ {kInvalidSlotIdx};
  size_t ActiveCount_ {0};
  uint64_t NextInsertSeq_ {1ULL};
  mutable ColdCIRPayloadStats Stats_ {};
};

} // namespace Wafex::GuestIR
