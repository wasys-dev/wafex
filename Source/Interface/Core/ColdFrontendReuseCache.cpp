// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"

#include <cstring>
#include <limits>

namespace Wafex::GuestIR {

ColdFrontendReuseCache::ColdFrontendReuseCache(size_t MaxEntries,
                                               size_t MaxTotalBytes) noexcept
    : MaxEntries_(MaxEntries), MaxTotalBytes_(MaxTotalBytes) {}

bool ColdFrontendReuseCache::IsKeyViewWellFormed(const ColdFrontendReuseKeyView& Key) noexcept {
  if (Key.RegionCodeSize > 0U &&
      (Key.RegionCodeSize - 1U) > std::numeric_limits<uint64_t>::max() - Key.BasePC) {
    return false;
  }
  if (!Key.HasPage2 && (Key.Page2Base != 0ULL || Key.Page2Size != 0U || Key.Page2BytesSize != 0U ||
                        Key.ProvenPage2Offset != 0U || Key.ProvenPage2SpanBytes != 0U)) {
    return false;
  }
  if (Key.HasPage2 &&
      (Key.Page2Base == 0ULL || Key.Page2Size == 0U ||
       (Key.Page2Size - 1U) > std::numeric_limits<uint64_t>::max() - Key.Page2Base)) {
    return false;
  }
  if (Key.Compat32 &&
      (Key.BasePC > 0xFFFFFFFFULL || Key.EntryPC > 0xFFFFFFFFULL ||
       Key.RegionCodeSize > 0x100000000ULL - Key.BasePC ||
       (Key.HasPage2 &&
        (Key.Page2Base > 0xFFFFFFFFULL ||
         Key.Page2Size > 0x100000000ULL - Key.Page2Base)))) {
    return false;
  }
  if (Key.HasPage2 && Key.Page2BytesSize != 0U &&
      (Key.Page2BytesPtr == nullptr ||
       static_cast<uint64_t>(Key.Page2BytesSize) != Key.Page2Size)) {
    return false;
  }
  if (static_cast<uint64_t>(Key.GuestBytesSize) != Key.RegionCodeSize) {
    return false;
  }
  if (Key.GuestBytesSize > 0U && Key.GuestBytesPtr == nullptr) {
    return false;
  }
  if (Key.ProvenPage1SpanBytes == 0U && Key.ProvenPage1Offset != 0U) {
    return false;
  }
  if (Key.ProvenPage1SpanBytes > 0U &&
      (static_cast<uint64_t>(Key.ProvenPage1Offset) > static_cast<uint64_t>(Key.GuestBytesSize) ||
       static_cast<uint64_t>(Key.ProvenPage1SpanBytes) >
           static_cast<uint64_t>(Key.GuestBytesSize) - static_cast<uint64_t>(Key.ProvenPage1Offset))) {
    return false;
  }
  if (Key.ProvenPage2SpanBytes == 0U && Key.ProvenPage2Offset != 0U) {
    return false;
  }
  if (Key.ProvenPage2SpanBytes > 0U &&
      (!Key.HasPage2 ||
       static_cast<uint64_t>(Key.ProvenPage2Offset) > static_cast<uint64_t>(Key.Page2BytesSize) ||
       static_cast<uint64_t>(Key.ProvenPage2SpanBytes) >
           static_cast<uint64_t>(Key.Page2BytesSize) - static_cast<uint64_t>(Key.ProvenPage2Offset))) {
    return false;
  }
  return true;
}

bool ColdFrontendReuseCache::IsKeyWellFormed(const ColdFrontendReuseKey& Key) noexcept {
  return IsKeyViewWellFormed(MakeKeyView(Key));
}

bool ColdFrontendReuseCache::IsRegionKindCompatible(FrontendRegionKind StoredKind,
                                                    bool StoredMultiblock,
                                                    FrontendRegionKind QueryKind,
                                                    bool QueryMultiblock,
                                                    bool StoredMultiblockClosed) noexcept {
  if (StoredMultiblock != QueryMultiblock) {
    return !StoredMultiblock &&
           QueryMultiblock &&
           StoredMultiblockClosed &&
           StoredKind == FrontendRegionKind::SingleBlockColdProbe &&
           QueryKind == FrontendRegionKind::MultiBlockJIT;
  }
  if (StoredMultiblock) {
    return StoredKind == FrontendRegionKind::MultiBlockJIT &&
           QueryKind == FrontendRegionKind::MultiBlockJIT;
  }
  switch (StoredKind) {
  case FrontendRegionKind::SingleBlockColdProbe:
    return QueryKind == FrontendRegionKind::SingleBlockColdProbe ||
           QueryKind == FrontendRegionKind::SingleBlockJIT;
  case FrontendRegionKind::SingleBlockJIT:
    return QueryKind == FrontendRegionKind::SingleBlockJIT;
  case FrontendRegionKind::MultiBlockJIT:
    return false;
  }
  return false;
}

ReuseRejectReason ColdFrontendReuseCache::ValidateMatchViewWithBytes(
    const ColdFrontendReuseKey& Stored,
    const uint8_t* StoredBytesPtr,
    size_t StoredBytesSize,
    const ColdFrontendReuseKeyView& Query,
    bool AllowCommonFrontend,
    const ColdFrontendArtifact* StoredArtifact,
    uint64_t StoredBytesHash,
    uint64_t QueryBytesHash,
    bool AllowSpanPrefix,
    size_t StoredBytesOffset,
    bool DeferPage2BoundaryCheck) noexcept {
  if (Stored.EntryPC != Query.EntryPC) {
    return (Stored.SessionId != Query.SessionId) ? ReuseRejectReason::SessionMismatch
           : (Stored.GuestArch != Query.GuestArch) ? ReuseRejectReason::ArchMismatch
           : !IsRegionKindCompatible(Stored.RegionKind, Stored.EnableMultiblock,
                                     Query.RegionKind, Query.EnableMultiblock,
                                     AllowCommonFrontend && Stored.MultiblockClosed)
                 ? ReuseRejectReason::MultiblockMismatch
                 : ReuseRejectReason::BoundaryMismatch;
  }
  if (Stored.SessionId != Query.SessionId) {
    return ReuseRejectReason::SessionMismatch;
  }
  if (Stored.GuestArch != Query.GuestArch) {
    return ReuseRejectReason::ArchMismatch;
  }
  if (!IsRegionKindCompatible(Stored.RegionKind, Stored.EnableMultiblock,
                              Query.RegionKind, Query.EnableMultiblock,
                              AllowCommonFrontend && Stored.MultiblockClosed)) {
    return ReuseRejectReason::MultiblockMismatch;
  }
  if (Stored.HasPage2 != Query.HasPage2) {
    return ReuseRejectReason::BoundaryMismatch;
  }
  if (!DeferPage2BoundaryCheck &&
      (Stored.Page2Base != Query.Page2Base || Stored.Page2Size != Query.Page2Size)) {
    return ReuseRejectReason::BoundaryMismatch;
  }
  // When AllowSpanPrefix is true (proven decoded span), allow guest-PC-anchored
  // containment across distinct BasePC slices (e.g. BasePC==EntryPC vs PageBase)
  // on the same 4 KiB page. Otherwise enforce exact boundary equality.
  size_t QuerySpanOffset = StoredBytesOffset;
  if (AllowSpanPrefix) {
    if (StoredBytesSize == 0U ||
        StoredBytesOffset > std::numeric_limits<uint64_t>::max() - Stored.BasePC) {
      return ReuseRejectReason::BoundaryMismatch;
    }
    const uint64_t StoredStartPC = Stored.BasePC + static_cast<uint64_t>(StoredBytesOffset);
    if ((Query.BasePC & ~4095ULL) != (StoredStartPC & ~4095ULL) ||
        Query.BasePC > StoredStartPC) {
      return ReuseRejectReason::BoundaryMismatch;
    }
    const uint64_t RelOff64 = StoredStartPC - Query.BasePC;
    if (RelOff64 > Query.GuestBytesSize || StoredBytesSize > Query.GuestBytesSize - RelOff64) {
      return ReuseRejectReason::BoundaryMismatch;
    }
    QuerySpanOffset = static_cast<size_t>(RelOff64);
  } else if (Stored.BasePC != Query.BasePC ||
             Stored.RegionCodeSize != Query.RegionCodeSize ||
             Stored.DecodedBytes != Query.DecodedBytes) {
    return ReuseRejectReason::BoundaryMismatch;
  }
  // Narrow explicit 32 -> 64 budget equivalence proof (never generalized to
  // smaller budgets or other region/mode changes). ProducerMaxInstructions is
  // recorded only at capture when a complete, closed, non-truncated block
  // with a terminal exit (Return or indirect jump) finished strictly below 32.
  // Pure Wasm-backend options may still differ under AllowCommonFrontend so
  // callers always lower with the QUERY's own backend options.
  const bool BudgetProof =
      AllowCommonFrontend &&
      StoredArtifact != nullptr &&
      Stored.MaxInstructions == 32U && Query.MaxInstructions == 64U &&
      Stored.RegionKind == FrontendRegionKind::SingleBlockColdProbe &&
      !Stored.EnableMultiblock &&
      Query.RegionKind == FrontendRegionKind::MultiBlockJIT && Query.EnableMultiblock &&
      Stored.MultiblockClosed && StoredArtifact->MultiblockClosed &&
      StoredArtifact->ProducerMaxInstructions == Stored.MaxInstructions &&
      StoredArtifact->WasPostRA && !StoredArtifact->HasTrailingPartialInsn &&
      StoredArtifact->DecodedInstructions > 0U &&
      StoredArtifact->DecodedInstructions < Stored.MaxInstructions &&
      StoredArtifact->DecodedInstructions < Query.MaxInstructions &&
      Stored.BudgetContextSafe && Query.BudgetContextSafe &&
      Stored.BudgetMemoryPages == Query.BudgetMemoryPages &&
      !Stored.Compat32 && !Query.Compat32 &&
      !Stored.TrapFlagOrSingleStep && !Query.TrapFlagOrSingleStep &&
      !Stored.HasPage2 && !Query.HasPage2 &&
      Stored.EntryPC == Stored.BasePC && Stored.RegionCodeSize > 0U &&
      Stored.RegionCodeSize <= 4096ULL - (Stored.EntryPC & 4095ULL) &&
      Stored.RegionCodeSize <= std::numeric_limits<uint64_t>::max() - Stored.EntryPC &&
      Stored.DecodedBytes == Stored.RegionCodeSize &&
      StoredArtifact->DecodedBytes == Stored.DecodedBytes &&
      StoredArtifact->ExactExceptionBoundaryPC > Stored.EntryPC &&
      StoredArtifact->ExactExceptionBoundaryPC - Stored.EntryPC <= Stored.RegionCodeSize;
  // ReadOnlyMemory (cold_read_only) ONLY gates CIR export (ExportPreRAToCIR3 /
  // ExportPostRAToCIR2B); it never enters FEX GenerateIR or CompileWasm64IR.
  // Allow it to differ ONLY when a cold probe falls back to a JIT query
  // (strict Take/Peek and probe-to-probe reuse remain exact-match).
  const bool ReadOnlyCompatible =
      (Stored.ReadOnlyMemory == Query.ReadOnlyMemory) ||
      (AllowCommonFrontend && Query.RegionKind != FrontendRegionKind::SingleBlockColdProbe);
  if ((Stored.MaxInstructions != Query.MaxInstructions && !BudgetProof) ||
      Stored.Compat32 != Query.Compat32 ||
      !ReadOnlyCompatible ||
      Stored.TrapFlagOrSingleStep != Query.TrapFlagOrSingleStep) {
    return ReuseRejectReason::OptionsMismatch;
  }
  if (!AllowCommonFrontend &&
      (Stored.EnableTailChaining != Query.EnableTailChaining ||
       Stored.HoistFastMemHelpers != Query.HoistFastMemHelpers ||
       Stored.ElideStraightlineBudgetCheck != Query.ElideStraightlineBudgetCheck ||
       Stored.InlineExternalTLB != Query.InlineExternalTLB ||
       Stored.AddressMode != Query.AddressMode ||
       Stored.DispatchMode != Query.DispatchMode)) {
    return ReuseRejectReason::OptionsMismatch;
  }
  if (Stored.PageAuthFlags != Query.PageAuthFlags) {
    return ReuseRejectReason::PageAuthMismatch;
  }
  if (Stored.CodePageEpoch != Query.CodePageEpoch) {
    return ReuseRejectReason::EpochMismatch;
  }
  if (AllowSpanPrefix) {
    // Guest-PC-anchored decoded-span match: Query[QuerySpanOffset, +StoredBytesSize)
    // was already proven contained on the same 4 KiB page above.
    if (StoredBytesSize == 0U ||
        QuerySpanOffset > Query.GuestBytesSize ||
        Query.GuestBytesSize - QuerySpanOffset < StoredBytesSize) {
      return ReuseRejectReason::BytesMismatch;
    }
    if (StoredBytesPtr == nullptr || Query.GuestBytesPtr == nullptr ||
        (StoredBytesHash != 0ULL && QueryBytesHash != 0ULL && StoredBytesHash != QueryBytesHash) ||
        std::memcmp(StoredBytesPtr, Query.GuestBytesPtr + QuerySpanOffset, StoredBytesSize) != 0) {
      return ReuseRejectReason::BytesMismatch;
    }
    return ReuseRejectReason::None;
  }
  if (StoredBytesSize != Query.GuestBytesSize) {
    return ReuseRejectReason::BytesMismatch;
  }
  if (StoredBytesHash != 0ULL && QueryBytesHash != 0ULL && StoredBytesHash != QueryBytesHash) {
    return ReuseRejectReason::BytesMismatch;
  }
  if (Query.GuestBytesSize > 0U &&
      (StoredBytesPtr == nullptr || Query.GuestBytesPtr == nullptr ||
       std::memcmp(StoredBytesPtr, Query.GuestBytesPtr, Query.GuestBytesSize) != 0)) {
    return ReuseRejectReason::BytesMismatch;
  }
  return ReuseRejectReason::None;
}

ReuseRejectReason ColdFrontendReuseCache::ValidateMatchView(const ColdFrontendReuseKey& Stored,
                                                            const ColdFrontendReuseKeyView& Query,
                                                            bool AllowCommonFrontend,
                                                            const ColdFrontendArtifact* StoredArtifact) noexcept {
  return ValidateMatchViewWithBytes(
      Stored, Stored.GuestBytes.data(), Stored.GuestBytes.size(),
      Query, AllowCommonFrontend, StoredArtifact);
}

ReuseRejectReason ColdFrontendReuseCache::ValidateMatch(const ColdFrontendReuseKey& Stored,
                                                        const ColdFrontendReuseKey& Query,
                                                        bool AllowCommonFrontend,
                                                        const ColdFrontendArtifact* StoredArtifact) noexcept {
  return ValidateMatchView(Stored, MakeKeyView(Query), AllowCommonFrontend, StoredArtifact);
}

bool ColdFrontendReuseCache::RangesOverlap(uint64_t ABase, uint64_t ASize,
                                           uint64_t BBase, uint64_t BSize) noexcept {
  if (ASize == 0ULL || BSize == 0ULL) {
    return false;
  }
  const uint64_t AMax = std::numeric_limits<uint64_t>::max();
  const uint64_t AEnd = ((ASize - 1ULL) > (AMax - ABase)) ? AMax : (ABase + (ASize - 1ULL));
  const uint64_t BEnd = ((BSize - 1ULL) > (AMax - BBase)) ? AMax : (BBase + (BSize - 1ULL));
  return ABase <= BEnd && BBase <= AEnd;
}

bool ColdFrontendReuseCache::PointInRange(uint64_t Point, uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL) {
    return false;
  }
  const uint64_t Max = std::numeric_limits<uint64_t>::max();
  const uint64_t End = ((Size - 1ULL) > (Max - Base)) ? Max : (Base + (Size - 1ULL));
  return Point >= Base && Point <= End;
}

uint64_t ColdFrontendReuseCache::HashGuestBytes64(const uint8_t* Data, size_t Size) noexcept {
  uint64_t H = 0xcbf29ce484222325ULL ^ static_cast<uint64_t>(Size);
  if (!Data || Size == 0U) {
    return H;
  }
  const uint8_t* P = Data;
  size_t Remaining = Size;
  while (Remaining >= 8U) {
    uint64_t Word = 0ULL;
    std::memcpy(&Word, P, sizeof(Word));
    H ^= Word;
    H *= 0x100000001b3ULL;
    H ^= H >> 32;
    P += 8U;
    Remaining -= 8U;
  }
  if (Remaining > 0U) {
    uint64_t Tail = 0ULL;
    std::memcpy(&Tail, P, Remaining);
    H ^= Tail;
    H *= 0x100000001b3ULL;
    H ^= H >> 32;
  }
  return H;
}

uint64_t ColdFrontendReuseCache::HashGuestBytes64(const std::vector<uint8_t>& Bytes) noexcept {
  return HashGuestBytes64(Bytes.data(), Bytes.size());
}

bool ColdFrontendReuseCache::HasEntryOnPage(uint64_t Address) const noexcept {
  if (ActiveCount_ == 0U) {
    return false;
  }
  if (PageBloomSaturated_) {
    return true;
  }
  const uint32_t Bit = PageBloomBit(Address);
  return ((PageBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL;
}

void ColdFrontendReuseCache::SetPcBloomBit(uint64_t EntryPC) noexcept {
  const uint32_t B1 = GuestPCBloomBit(EntryPC);
  const uint32_t B2 = GuestPCBloomBit2(EntryPC);
  PcBloom_[B1 >> 6] |= (1ULL << (B1 & 63U));
  PcBloom_[B2 >> 6] |= (1ULL << (B2 & 63U));
}

void ColdFrontendReuseCache::SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL || PageBloomSaturated_) {
    return;
  }
  const uint64_t FirstPage = Base >> 12;
  const uint64_t Max = std::numeric_limits<uint64_t>::max();
  const uint64_t End = ((Size - 1ULL) > (Max - Base)) ? Max : (Base + (Size - 1ULL));
  const uint64_t LastPage = End >> 12;
  if (LastPage - FirstPage >= 64ULL) {
    PageBloomSaturated_ = true;
    return;
  }
  for (uint64_t Pg = FirstPage; Pg <= LastPage; ++Pg) {
    const uint32_t Bit = PageBloomBit(Pg << 12);
    PageBloom_[Bit >> 6] |= (1ULL << (Bit & 63U));
  }
}

void ColdFrontendReuseCache::SetPageBloomForKey(const ColdFrontendReuseKey& Key) noexcept {
  SetPageBloomForRange(Key.EntryPC, 1ULL);
  SetPageBloomForRange(Key.BasePC, Key.RegionCodeSize);
  if (Key.HasPage2) {
    SetPageBloomForRange(Key.Page2Base, Key.Page2Size);
  }
}

bool ColdFrontendReuseCache::PageRangeMayHit(uint64_t Base, uint64_t Size) const noexcept {
  if (ActiveCount_ == 0U || Size == 0ULL) {
    return false;
  }
  if (PageBloomSaturated_) {
    return true;
  }
  const uint64_t FirstPage = Base >> 12;
  const uint64_t Max = std::numeric_limits<uint64_t>::max();
  const uint64_t End = ((Size - 1ULL) > (Max - Base)) ? Max : (Base + (Size - 1ULL));
  const uint64_t LastPage = End >> 12;
  if (LastPage - FirstPage >= 16ULL) {
    return true;
  }
  for (uint64_t Pg = FirstPage; Pg <= LastPage; ++Pg) {
    const uint32_t Bit = PageBloomBit(Pg << 12);
    if (((PageBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL) {
      return true;
    }
  }
  return false;
}

void ColdFrontendReuseCache::RebuildFilters() noexcept {
  for (auto& W : PcBloom_) {
    W = 0ULL;
  }
  for (auto& W : PageBloom_) {
    W = 0ULL;
  }
  PageBloomSaturated_ = false;
  EvictsSinceBloomRefresh_ = 0U;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    const auto& K = Slots_[Idx].Data.Key;
    SetPcBloomBit(K.EntryPC);
    SetPageBloomForKey(K);
  }
}

void ColdFrontendReuseCache::IndexInsert(uint32_t SlotIdx) noexcept {
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(MixPC64(Slots_[SlotIdx].Data.Key.EntryPC)) & Mask;
  while (PcIndex_[Pos] != kInvalidSlotIdx) {
    Pos = (Pos + 1U) & Mask;
  }
  PcIndex_[Pos] = SlotIdx;
}

void ColdFrontendReuseCache::IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept {
  if (PcIndex_.empty()) {
    return;
  }
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(MixPC64(OldEntryPC)) & Mask;
  bool Found = false;
  for (size_t Step = 0; Step < PcIndex_.size(); ++Step) {
    const uint32_t CurVal = PcIndex_[Pos];
    if (CurVal == SlotIdx) {
      Found = true;
      break;
    }
    if (CurVal == kInvalidSlotIdx) {
      return;
    }
    Pos = (Pos + 1U) & Mask;
  }
  if (!Found) {
    return;
  }
  // Tombstone-free Knuth backward-shift delete preserving probe chains.
  size_t Empty = Pos;
  size_t Cur = (Empty + 1U) & Mask;
  while (PcIndex_[Cur] != kInvalidSlotIdx) {
    const uint32_t Cand = PcIndex_[Cur];
    const size_t Home = static_cast<size_t>(MixPC64(Slots_[Cand].Data.Key.EntryPC)) & Mask;
    const size_t DistCur = (Cur - Home) & Mask;
    const size_t DistEmpty = (Cur - Empty) & Mask;
    if (DistCur >= DistEmpty) {
      PcIndex_[Empty] = Cand;
      Empty = Cur;
    }
    Cur = (Cur + 1U) & Mask;
  }
  PcIndex_[Empty] = kInvalidSlotIdx;
}

void ColdFrontendReuseCache::RebuildIndex() noexcept {
  if (PcIndex_.empty()) {
    return;
  }
  for (auto& V : PcIndex_) {
    V = kInvalidSlotIdx;
  }
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdFrontendReuseCache::EnsureIndexCapacity() {
  if (PcIndex_.empty()) {
    PcIndex_.assign(16U, kInvalidSlotIdx);
    return;
  }
  if ((ActiveCount_ + 1U) * 2U <= PcIndex_.size()) {
    return;
  }
  const size_t NewSize = PcIndex_.size() * 2U;
  PcIndex_.assign(NewSize, kInvalidSlotIdx);
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdFrontendReuseCache::UnlinkActive(uint32_t Idx) noexcept {
  auto& N = Slots_[Idx];
  if (N.Prev != kInvalidSlotIdx) {
    Slots_[N.Prev].Next = N.Next;
  } else {
    Head_ = N.Next;
  }
  if (N.Next != kInvalidSlotIdx) {
    Slots_[N.Next].Prev = N.Prev;
  } else {
    Tail_ = N.Prev;
  }
  N.Prev = kInvalidSlotIdx;
  N.Next = kInvalidSlotIdx;
}

void ColdFrontendReuseCache::PushFrontActive(uint32_t Idx) noexcept {
  auto& N = Slots_[Idx];
  N.Prev = kInvalidSlotIdx;
  N.Next = Head_;
  if (Head_ != kInvalidSlotIdx) {
    Slots_[Head_].Prev = Idx;
  } else {
    Tail_ = Idx;
  }
  Head_ = Idx;
}

void ColdFrontendReuseCache::MoveToFront(uint32_t Idx) noexcept {
  if (Idx == Head_) {
    return;
  }
  UnlinkActive(Idx);
  PushFrontActive(Idx);
}

uint32_t ColdFrontendReuseCache::SelectEvictionVictim(uint32_t ExcludeIdx) noexcept {
  uint32_t Cand = (Tail_ == ExcludeIdx && Tail_ != kInvalidSlotIdx)
                      ? Slots_[Tail_].Prev
                      : Tail_;
  for (uint32_t Step = 0U; Step < kMaxEvictScan && Cand != kInvalidSlotIdx; ++Step) {
    if (Cand == ExcludeIdx) {
      Cand = Slots_[Cand].Prev;
      continue;
    }
    if (Slots_[Cand].ReuseToken > 0U) {
      --Slots_[Cand].ReuseToken;
      const uint32_t NextCand = Slots_[Cand].Prev;
      MoveToFront(Cand);
      ++Stats_.SecondChancePromotions;
      Cand = (NextCand == ExcludeIdx && NextCand != kInvalidSlotIdx)
                 ? Slots_[NextCand].Prev
                 : NextCand;
      continue;
    }
    return Cand;
  }
  if (Cand != kInvalidSlotIdx && Cand != ExcludeIdx) {
    return Cand;
  }
  if (Tail_ != ExcludeIdx && Tail_ != kInvalidSlotIdx) {
    return Tail_;
  }
  return (Tail_ != kInvalidSlotIdx) ? Slots_[Tail_].Prev : kInvalidSlotIdx;
}

void ColdFrontendReuseCache::FreeActiveSlotNoRebuild(uint32_t Idx) noexcept {
  auto& N = Slots_[Idx];
  if (!N.Active) {
    return;
  }
  UnlinkActive(Idx);
  N.Active = false;
  N.ReuseToken = 0U;
  --ActiveCount_;
  TotalStorageBytes_ = (TotalStorageBytes_ >= N.StoredBytes) ? (TotalStorageBytes_ - N.StoredBytes) : 0U;
  N.StoredBytes = 0U;
  N.BytesHash = 0ULL;
  N.Data.Key.GuestBytes.clear();
  N.Data.Artifact.Payload.clear();
  N.Next = FreeHead_;
  FreeHead_ = Idx;
}

void ColdFrontendReuseCache::RecordReject(ReuseRejectReason Reason) noexcept {
  switch (Reason) {
  case ReuseRejectReason::None:
    return;
  case ReuseRejectReason::CacheMiss:
    ++Stats_.Misses;
    return;
  case ReuseRejectReason::SessionMismatch:
    ++Stats_.RejectSession;
    return;
  case ReuseRejectReason::ArchMismatch:
    ++Stats_.RejectArch;
    return;
  case ReuseRejectReason::MultiblockMismatch:
    ++Stats_.RejectMultiblock;
    return;
  case ReuseRejectReason::BoundaryMismatch:
    ++Stats_.RejectBoundary;
    return;
  case ReuseRejectReason::OptionsMismatch:
    ++Stats_.RejectOptions;
    return;
  case ReuseRejectReason::PageAuthMismatch:
    ++Stats_.RejectPageAuth;
    return;
  case ReuseRejectReason::EpochMismatch:
    ++Stats_.RejectEpoch;
    return;
  case ReuseRejectReason::BytesMismatch:
    ++Stats_.RejectBytes;
    return;
  }
}

namespace {
void AssignKeyPreservingCapacity(ColdFrontendReuseKey& Dst, const ColdFrontendReuseKey& Src) {
  Dst.GuestArch = Src.GuestArch;
  Dst.EntryPC = Src.EntryPC;
  Dst.BasePC = Src.BasePC;
  Dst.RegionCodeSize = Src.RegionCodeSize;
  Dst.DecodedBytes = Src.DecodedBytes;
  Dst.HasPage2 = Src.HasPage2;
  Dst.Page2Base = Src.Page2Base;
  Dst.Page2Size = Src.Page2Size;
  Dst.GuestBytes.assign(Src.GuestBytes.begin(), Src.GuestBytes.end());
  Dst.MaxInstructions = Src.MaxInstructions;
  Dst.BudgetContextSafe = Src.BudgetContextSafe;
  Dst.BudgetMemoryPages = Src.BudgetMemoryPages;
  Dst.Compat32 = Src.Compat32;
  Dst.EnableMultiblock = Src.EnableMultiblock;
  Dst.MultiblockClosed = Src.MultiblockClosed;
  Dst.EnableTailChaining = Src.EnableTailChaining;
  Dst.HoistFastMemHelpers = Src.HoistFastMemHelpers;
  Dst.ElideStraightlineBudgetCheck = Src.ElideStraightlineBudgetCheck;
  Dst.InlineExternalTLB = Src.InlineExternalTLB;
  Dst.ReadOnlyMemory = Src.ReadOnlyMemory;
  Dst.TrapFlagOrSingleStep = Src.TrapFlagOrSingleStep;
  Dst.AddressMode = Src.AddressMode;
  Dst.DispatchMode = Src.DispatchMode;
  Dst.RegionKind = Src.RegionKind;
  Dst.CodePageEpoch = Src.CodePageEpoch;
  Dst.PageAuthFlags = Src.PageAuthFlags;
  Dst.SessionId = Src.SessionId;
}

void AssignArtifactPreservingCapacity(ColdFrontendArtifact& Dst, const ColdFrontendArtifact& Src) {
  Dst.DecodedInstructions = Src.DecodedInstructions;
  Dst.DecodedBytes = Src.DecodedBytes;
  Dst.ExactExceptionBoundaryPC = Src.ExactExceptionBoundaryPC;
  Dst.PageAuthFlags = Src.PageAuthFlags;
  Dst.HasTrailingPartialInsn = Src.HasTrailingPartialInsn;
  Dst.WasPostRA = Src.WasPostRA;
  Dst.MultiblockClosed = Src.MultiblockClosed;
  Dst.ProducerMaxInstructions = Src.ProducerMaxInstructions;
  Dst.Payload.assign(Src.Payload.begin(), Src.Payload.end());
}
} // namespace

bool ColdFrontendReuseCache::Store(const ColdFrontendReuseKey& Key,
                                   const ColdFrontendArtifact& Artifact) {
  if (MaxEntries_ == 0U || MaxTotalBytes_ == 0U || !IsKeyWellFormed(Key)) {
    return false;
  }
  if (Key.GuestBytes.size() > std::numeric_limits<size_t>::max() - Artifact.Payload.size()) {
    return false;
  }
  const size_t EntryBytes = Key.GuestBytes.size() + Artifact.Payload.size();
  if (EntryBytes > MaxSingleEntryBytes_ || EntryBytes > MaxTotalBytes_) {
    return false;
  }
  if (Artifact.PageAuthFlags != Key.PageAuthFlags) {
    return false;
  }
  if (Artifact.ProducerMaxInstructions != 0U &&
      (Artifact.ProducerMaxInstructions != 32U ||
       Key.MaxInstructions != 32U ||
       !Key.BudgetContextSafe ||
       !Key.MultiblockClosed ||
       !Artifact.MultiblockClosed ||
       !Artifact.WasPostRA ||
       Artifact.HasTrailingPartialInsn ||
       Artifact.DecodedInstructions == 0U ||
       Artifact.DecodedInstructions >= 32U)) {
    return false;
  }

  const uint64_t NewBytesHash = HashGuestBytes64(Key.GuestBytes);
  // O(1) duplicate check via flat open-addressed EntryPC index.
  if (!PcIndex_.empty() && HasEntryForGuestPC(Key.EntryPC)) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(MixPC64(Key.EntryPC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      auto& E = Slots_[Idx].Data;
      if (E.Key.EntryPC == Key.EntryPC &&
          E.Key.BasePC == Key.BasePC &&
          E.Key.SessionId == Key.SessionId &&
          E.Key.RegionKind == Key.RegionKind &&
          E.Key.MaxInstructions == Key.MaxInstructions &&
          E.Key.HasPage2 == Key.HasPage2 &&
          E.Key.Page2Base == Key.Page2Base &&
          E.Key.Page2Size == Key.Page2Size &&
          E.Key.CodePageEpoch == Key.CodePageEpoch &&
          E.Key.PageAuthFlags == Key.PageAuthFlags) {
        const size_t OldBytes = Slots_[Idx].StoredBytes;
        size_t EffectiveBytes = (TotalStorageBytes_ >= OldBytes) ? (TotalStorageBytes_ - OldBytes) : 0U;
        bool Evicted = false;
        while (ActiveCount_ > 1U && EntryBytes > MaxTotalBytes_ - EffectiveBytes) {
          const uint32_t EvictIdx = SelectEvictionVictim(Idx);
          if (EvictIdx == kInvalidSlotIdx || EvictIdx == Idx) {
            break;
          }
          const size_t EvictBytes = Slots_[EvictIdx].StoredBytes;
          EffectiveBytes = (EffectiveBytes >= EvictBytes) ? (EffectiveBytes - EvictBytes) : 0U;
          IndexErase(EvictIdx, Slots_[EvictIdx].Data.Key.EntryPC);
          FreeActiveSlotNoRebuild(EvictIdx);
          ++Stats_.Evictions;
          ++EvictsSinceBloomRefresh_;
          ++Stats_.ByteBudgetEvictions;
          Evicted = true;
        }
        const bool PageShapeChanged =
            E.Key.RegionCodeSize != Key.RegionCodeSize ||
            E.Key.HasPage2 != Key.HasPage2 ||
            E.Key.Page2Base != Key.Page2Base ||
            E.Key.Page2Size != Key.Page2Size;
        AssignKeyPreservingCapacity(E.Key, Key);
        AssignArtifactPreservingCapacity(E.Artifact, Artifact);
        Slots_[Idx].BytesHash = NewBytesHash;
        Slots_[Idx].StoredBytes = EntryBytes;
        Slots_[Idx].ReuseToken = 0U;
        TotalStorageBytes_ = EffectiveBytes + EntryBytes;
        MoveToFront(Idx);
        if (Evicted || PageShapeChanged) {
          RebuildFilters();
        }
        return true;
      }
    }
  }

  bool Evicted = false;
  uint32_t Target = kInvalidSlotIdx;
  if (ActiveCount_ >= MaxEntries_ || (ActiveCount_ > 0U && EntryBytes > MaxTotalBytes_ - TotalStorageBytes_)) {
    Target = SelectEvictionVictim();
    const bool ByteEvict = (ActiveCount_ < MaxEntries_);
    IndexErase(Target, Slots_[Target].Data.Key.EntryPC);
    TotalStorageBytes_ = (TotalStorageBytes_ >= Slots_[Target].StoredBytes)
        ? (TotalStorageBytes_ - Slots_[Target].StoredBytes) : 0U;
    Slots_[Target].StoredBytes = 0U;
    Slots_[Target].ReuseToken = 0U;
    MoveToFront(Target);
    ++Stats_.Evictions;
    ++EvictsSinceBloomRefresh_;
    if (ByteEvict) {
      ++Stats_.ByteBudgetEvictions;
    }
    Evicted = true;
    while (ActiveCount_ > 1U && EntryBytes > MaxTotalBytes_ - TotalStorageBytes_) {
      const uint32_t ExtraIdx = SelectEvictionVictim(Target);
      if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) {
        break;
      }
      IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
      FreeActiveSlotNoRebuild(ExtraIdx);
      ++Stats_.Evictions;
      ++EvictsSinceBloomRefresh_;
      ++Stats_.ByteBudgetEvictions;
    }
  } else {
    EnsureIndexCapacity();
    if (FreeHead_ != kInvalidSlotIdx) {
      Target = FreeHead_;
      FreeHead_ = Slots_[Target].Next;
    } else {
      if (Slots_.size() >= kInvalidSlotIdx) {
        return false;
      }
      Target = static_cast<uint32_t>(Slots_.size());
      Slots_.emplace_back();
    }
    Slots_[Target].Active = true;
    Slots_[Target].ReuseToken = 0U;
    ++ActiveCount_;
    PushFrontActive(Target);
  }

  auto& Dst = Slots_[Target].Data;
  AssignKeyPreservingCapacity(Dst.Key, Key);
  AssignArtifactPreservingCapacity(Dst.Artifact, Artifact);
  Slots_[Target].BytesHash = NewBytesHash;
  Slots_[Target].StoredBytes = EntryBytes;
  TotalStorageBytes_ += EntryBytes;
  IndexInsert(Target);

  SetPcBloomBit(Key.EntryPC);
  SetPageBloomForKey(Key);
  if (Evicted) {
    const size_t RefreshThresh = std::max<size_t>(MaxEntries_ / 2U, 64U);
    if (EvictsSinceBloomRefresh_ >= RefreshThresh) {
      RebuildFilters();
    }
  }
  return true;
}

uint32_t ColdFrontendReuseCache::FindBestCandidate(const ColdFrontendReuseKeyView& Query,
                                                   ReuseRejectReason& OutReason,
                                                   bool AllowCommonFrontend) const noexcept {
  OutReason = ReuseRejectReason::CacheMiss;
  if (ActiveCount_ == 0U || PcIndex_.empty()) {
    return kInvalidSlotIdx;
  }

  const bool EntryBloom = MayContainEntryPC(Query.EntryPC);
  const bool BaseBloom = MayContainEntryPC(Query.BasePC);
  if (!EntryBloom && !BaseBloom) {
    return kInvalidSlotIdx;
  }

  // O(1) probe on Query.EntryPC via flat open-addressed index table.
  bool SawSameSessionMismatch = false;
  ReuseRejectReason SameSessionReason = ReuseRejectReason::CacheMiss;
  uint32_t OtherSessionIdx = kInvalidSlotIdx;
  uint32_t BestCrossModeIdx = kInvalidSlotIdx;
  if (EntryBloom) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(MixPC64(Query.EntryPC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& Slot = Slots_[Idx];
      const auto& E = Slot.Data;
      if (E.Key.EntryPC != Query.EntryPC) {
        continue;
      }
      if (E.Key.SessionId != Query.SessionId) {
        if (OtherSessionIdx == kInvalidSlotIdx) {
          OtherSessionIdx = Idx;
        }
        continue;
      }
      const ReuseRejectReason Reason = ValidateMatchView(E.Key, Query, AllowCommonFrontend, &E.Artifact);
      if (Reason == ReuseRejectReason::None) {
        if (E.Key.RegionKind == Query.RegionKind &&
            E.Key.EnableMultiblock == Query.EnableMultiblock &&
            E.Key.MaxInstructions == Query.MaxInstructions) {
          OutReason = ReuseRejectReason::None;
          return Idx;
        }
        if (BestCrossModeIdx == kInvalidSlotIdx) {
          BestCrossModeIdx = Idx;
        }
        continue;
      }
      if (!SawSameSessionMismatch) {
        SawSameSessionMismatch = true;
        SameSessionReason = Reason;
      }
    }
    if (BestCrossModeIdx != kInvalidSlotIdx) {
      OutReason = ReuseRejectReason::None;
      return BestCrossModeIdx;
    }
    if (SawSameSessionMismatch) {
      OutReason = SameSessionReason;
      return kInvalidSlotIdx;
    }
    if (OtherSessionIdx != kInvalidSlotIdx) {
      const auto& E = Slots_[OtherSessionIdx].Data;
      OutReason = ValidateMatchView(E.Key, Query, AllowCommonFrontend, &E.Artifact);
      return kInvalidSlotIdx;
    }
  }

  // Rare diagnostic fallback: report BoundaryMismatch if another entry shares BasePC.
  if (BaseBloom && Query.BasePC != Query.EntryPC) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(MixPC64(Query.BasePC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& E = Slots_[Idx].Data;
      if (E.Key.SessionId == Query.SessionId && E.Key.BasePC == Query.BasePC) {
        OutReason = ValidateMatchView(E.Key, Query, AllowCommonFrontend, &E.Artifact);
        return kInvalidSlotIdx;
      }
    }
  }
  return kInvalidSlotIdx;
}

bool ColdFrontendReuseCache::LookupAndTakeView(const ColdFrontendReuseKeyView& Key,
                                               ColdFrontendArtifact& OutArtifact,
                                               ReuseRejectReason& OutReason,
                                               bool AllowCommonFrontend) {
  if (!MayContainEntryPC(Key.EntryPC) && !MayContainEntryPC(Key.BasePC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    RecordReject(OutReason);
    return false;
  }
  if (!IsKeyViewWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    return false;
  }

  const uint32_t Idx = FindBestCandidate(Key, OutReason, AllowCommonFrontend);
  if (Idx == kInvalidSlotIdx) {
    RecordReject(OutReason);
    return false;
  }

  const uint64_t OldPC = Slots_[Idx].Data.Key.EntryPC;
  std::swap(OutArtifact, Slots_[Idx].Data.Artifact);
  IndexErase(Idx, OldPC);
  FreeActiveSlotNoRebuild(Idx);
  RebuildFilters();
  ++Stats_.Hits;
  OutReason = ReuseRejectReason::None;
  return true;
}

const ColdFrontendArtifact* ColdFrontendReuseCache::LookupReusableDirect(
    const ColdFrontendReuseKeyView& Key,
    ReuseRejectReason& OutReason,
    bool AllowCommonFrontend) noexcept {
  if (!MayContainEntryPC(Key.EntryPC) && !MayContainEntryPC(Key.BasePC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    RecordReject(OutReason);
    return nullptr;
  }
  if (!IsKeyViewWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    return nullptr;
  }
  const uint32_t Idx = FindBestCandidate(Key, OutReason, AllowCommonFrontend);
  if (Idx == kInvalidSlotIdx) {
    RecordReject(OutReason);
    return nullptr;
  }
  if (Slots_[Idx].ReuseToken < kMaxReuseToken) {
    ++Slots_[Idx].ReuseToken;
  }
  MoveToFront(Idx);
  ++Stats_.Hits;
  OutReason = ReuseRejectReason::None;
  return &Slots_[Idx].Data.Artifact;
}

bool ColdFrontendReuseCache::LookupReusableView(const ColdFrontendReuseKeyView& Key,
                                                ColdFrontendArtifact& OutArtifact,
                                                ReuseRejectReason& OutReason,
                                                bool AllowCommonFrontend) {
  const ColdFrontendArtifact* Art = LookupReusableDirect(Key, OutReason, AllowCommonFrontend);
  if (!Art) {
    return false;
  }
  AssignArtifactPreservingCapacity(OutArtifact, *Art);
  return true;
}

bool ColdFrontendReuseCache::PeekReusableView(const ColdFrontendReuseKeyView& Key,
                                              ColdFrontendArtifact& OutArtifact,
                                              ReuseRejectReason& OutReason,
                                              bool AllowCommonFrontend) const {
  if (!MayContainEntryPC(Key.EntryPC) && !MayContainEntryPC(Key.BasePC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    return false;
  }
  if (!IsKeyViewWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    return false;
  }
  const uint32_t Idx = FindBestCandidate(Key, OutReason, AllowCommonFrontend);
  if (Idx == kInvalidSlotIdx) {
    return false;
  }
  AssignArtifactPreservingCapacity(OutArtifact, Slots_[Idx].Data.Artifact);
  OutReason = ReuseRejectReason::None;
  return true;
}

bool ColdFrontendReuseCache::Take(const ColdFrontendReuseKey& Key,
                                  ColdFrontendArtifact& OutArtifact,
                                  ReuseRejectReason& OutReason) {
  return LookupAndTakeView(MakeKeyView(Key), OutArtifact, OutReason, false);
}

bool ColdFrontendReuseCache::Peek(const ColdFrontendReuseKey& Key,
                                  ColdFrontendArtifact& OutArtifact,
                                  ReuseRejectReason& OutReason) const {
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    return false;
  }

  const uint32_t Idx = FindBestCandidate(MakeKeyView(Key), OutReason);
  if (Idx == kInvalidSlotIdx) {
    return false;
  }

  OutArtifact = Slots_[Idx].Data.Artifact;
  OutReason = ReuseRejectReason::None;
  return true;
}

bool ColdFrontendReuseCache::TakeCommonFrontend(const ColdFrontendReuseKey& Key,
                                                ColdFrontendArtifact& OutArtifact,
                                                ReuseRejectReason& OutReason) {
  return LookupAndTakeView(MakeKeyView(Key), OutArtifact, OutReason, true);
}

bool ColdFrontendReuseCache::PeekCommonFrontend(const ColdFrontendReuseKey& Key,
                                                ColdFrontendArtifact& OutArtifact,
                                                ReuseRejectReason& OutReason) const {
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    return false;
  }

  const uint32_t Idx = FindBestCandidate(MakeKeyView(Key), OutReason, true);
  if (Idx == kInvalidSlotIdx) {
    return false;
  }

  OutArtifact = Slots_[Idx].Data.Artifact;
  OutReason = ReuseRejectReason::None;
  return true;
}

size_t ColdFrontendReuseCache::InvalidateAll() noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    FreeActiveSlotNoRebuild(Idx);
    ++Removed;
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  Stats_.Invalidations += Removed;
  return Removed;
}

size_t ColdFrontendReuseCache::InvalidateByPC(uint64_t PC) noexcept {
  if (!HasEntryOnPage(PC)) {
    return 0; // O(1) page-bloom fast exit.
  }
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    const auto& K = Slots_[Idx].Data.Key;
    const bool Match =
        (K.EntryPC == PC) ||
        PointInRange(PC, K.BasePC, K.RegionCodeSize) ||
        (K.HasPage2 && PointInRange(PC, K.Page2Base, K.Page2Size));
    if (Match) {
      FreeActiveSlotNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  Stats_.Invalidations += Removed;
  return Removed;
}

size_t ColdFrontendReuseCache::InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL || !PageRangeMayHit(Base, Size)) {
    return 0; // O(1) page-bloom fast exit.
  }
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    const auto& K = Slots_[Idx].Data.Key;
    const bool Match =
        PointInRange(K.EntryPC, Base, Size) ||
        RangesOverlap(K.BasePC, K.RegionCodeSize, Base, Size) ||
        (K.HasPage2 && RangesOverlap(K.Page2Base, K.Page2Size, Base, Size));
    if (Match) {
      FreeActiveSlotNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  Stats_.Invalidations += Removed;
  return Removed;
}

size_t ColdFrontendReuseCache::InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    if (Slots_[Idx].Data.Key.CodePageEpoch < MinEpoch) {
      FreeActiveSlotNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  Stats_.Invalidations += Removed;
  return Removed;
}

size_t ColdFrontendReuseCache::InvalidateSession(uint64_t SessionId) noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    if (Slots_[Idx].Data.Key.SessionId == SessionId) {
      FreeActiveSlotNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  Stats_.Invalidations += Removed;
  return Removed;
}

} // namespace Wafex::GuestIR
