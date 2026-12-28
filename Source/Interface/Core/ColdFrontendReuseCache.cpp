// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"

#include <cstring>
#include <limits>

namespace Wafex::GuestIR {

ColdFrontendReuseCache::ColdFrontendReuseCache(size_t MaxEntries) noexcept
    : MaxEntries_(MaxEntries) {}

bool ColdFrontendReuseCache::IsKeyWellFormed(const ColdFrontendReuseKey& Key) noexcept {
  if (!Key.HasPage2 && (Key.Page2Base != 0ULL || Key.Page2Size != 0U)) {
    return false;
  }
  if (Key.HasPage2 && Key.Page2Size == 0U) {
    return false;
  }
  if (Key.GuestBytes.size() != static_cast<size_t>(Key.RegionCodeSize)) {
    return false;
  }
  return true;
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

ReuseRejectReason ColdFrontendReuseCache::ValidateMatch(const ColdFrontendReuseKey& Stored,
                                                        const ColdFrontendReuseKey& Query,
                                                        bool AllowCommonFrontend,
                                                        const ColdFrontendArtifact* StoredArtifact) noexcept {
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
  if (Stored.EntryPC != Query.EntryPC ||
      Stored.BasePC != Query.BasePC ||
      Stored.RegionCodeSize != Query.RegionCodeSize ||
      Stored.DecodedBytes != Query.DecodedBytes ||
      Stored.HasPage2 != Query.HasPage2 ||
      Stored.Page2Base != Query.Page2Base ||
      Stored.Page2Size != Query.Page2Size) {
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
  if (Stored.GuestBytes != Query.GuestBytes) {
    return ReuseRejectReason::BytesMismatch;
  }
  return ReuseRejectReason::None;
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

uint64_t ColdFrontendReuseCache::HashGuestBytes64(const std::vector<uint8_t>& Bytes) noexcept {
  uint64_t H = 0xcbf29ce484222325ULL ^ static_cast<uint64_t>(Bytes.size());
  const uint8_t* P = Bytes.data();
  size_t Remaining = Bytes.size();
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

bool ColdFrontendReuseCache::HasEntryForGuestPC(uint64_t EntryPC) const noexcept {
  if (ActiveCount_ == 0U) {
    return false;
  }
  const uint32_t Bit = GuestPCBloomBit(EntryPC);
  return ((PcBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL;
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
  const uint32_t Bit = GuestPCBloomBit(EntryPC);
  PcBloom_[Bit >> 6] |= (1ULL << (Bit & 63U));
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

void ColdFrontendReuseCache::FreeActiveSlotNoRebuild(uint32_t Idx) noexcept {
  auto& N = Slots_[Idx];
  if (!N.Active) {
    return;
  }
  UnlinkActive(Idx);
  N.Active = false;
  --ActiveCount_;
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

bool ColdFrontendReuseCache::Store(const ColdFrontendReuseKey& Key,
                                   const ColdFrontendArtifact& Artifact) {
  if (MaxEntries_ == 0U || !IsKeyWellFormed(Key)) {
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
          E.Key.RegionKind == Key.RegionKind) {
        const bool PageShapeChanged =
            E.Key.RegionCodeSize != Key.RegionCodeSize ||
            E.Key.HasPage2 != Key.HasPage2 ||
            E.Key.Page2Base != Key.Page2Base ||
            E.Key.Page2Size != Key.Page2Size;
        auto SavedBytes = std::move(E.Key.GuestBytes);
        E.Key = Key;
        SavedBytes.assign(Key.GuestBytes.begin(), Key.GuestBytes.end());
        E.Key.GuestBytes = std::move(SavedBytes);
        auto SavedPayload = std::move(E.Artifact.Payload);
        E.Artifact = Artifact;
        SavedPayload.assign(Artifact.Payload.begin(), Artifact.Payload.end());
        E.Artifact.Payload = std::move(SavedPayload);
        Slots_[Idx].BytesHash = NewBytesHash;
        MoveToFront(Idx);
        if (PageShapeChanged) {
          RebuildFilters();
        }
        return true;
      }
    }
  }

  bool Evicted = false;
  uint32_t Target = kInvalidSlotIdx;
  if (ActiveCount_ >= MaxEntries_) {
    Target = Tail_;
    IndexErase(Target, Slots_[Target].Data.Key.EntryPC);
    MoveToFront(Target);
    ++Stats_.Evictions;
    Evicted = true;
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
    ++ActiveCount_;
    PushFrontActive(Target);
  }

  auto& Dst = Slots_[Target].Data;
  auto SavedBytes = std::move(Dst.Key.GuestBytes);
  Dst.Key = Key;
  SavedBytes.assign(Key.GuestBytes.begin(), Key.GuestBytes.end());
  Dst.Key.GuestBytes = std::move(SavedBytes);
  auto SavedPayload = std::move(Dst.Artifact.Payload);
  Dst.Artifact = Artifact;
  SavedPayload.assign(Artifact.Payload.begin(), Artifact.Payload.end());
  Dst.Artifact.Payload = std::move(SavedPayload);
  Slots_[Target].BytesHash = NewBytesHash;
  IndexInsert(Target);

  if (Evicted) {
    RebuildFilters();
  } else {
    SetPcBloomBit(Key.EntryPC);
    SetPageBloomForKey(Key);
  }
  return true;
}

uint32_t ColdFrontendReuseCache::FindBestCandidate(const ColdFrontendReuseKey& Query,
                                                   ReuseRejectReason& OutReason,
                                                   bool AllowCommonFrontend) const noexcept {
  OutReason = ReuseRejectReason::CacheMiss;
  if (ActiveCount_ == 0U || PcIndex_.empty()) {
    return kInvalidSlotIdx;
  }

  const bool EntryBloom = HasEntryForGuestPC(Query.EntryPC);
  const bool BaseBloom = HasEntryForGuestPC(Query.BasePC);
  if (!EntryBloom && !BaseBloom) {
    return kInvalidSlotIdx;
  }

  // O(1) probe on Query.EntryPC via flat open-addressed index table.
  bool SawSameSessionMismatch = false;
  ReuseRejectReason SameSessionReason = ReuseRejectReason::CacheMiss;
  uint32_t OtherSessionIdx = kInvalidSlotIdx;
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
      const ReuseRejectReason Reason = ValidateMatch(E.Key, Query, AllowCommonFrontend, &E.Artifact);
      if (Reason == ReuseRejectReason::None) {
        OutReason = ReuseRejectReason::None;
        return Idx;
      }
      if (!SawSameSessionMismatch) {
        SawSameSessionMismatch = true;
        SameSessionReason = Reason;
      }
    }
    if (SawSameSessionMismatch) {
      OutReason = SameSessionReason;
      return kInvalidSlotIdx;
    }
    if (OtherSessionIdx != kInvalidSlotIdx) {
      const auto& E = Slots_[OtherSessionIdx].Data;
      OutReason = ValidateMatch(E.Key, Query, AllowCommonFrontend, &E.Artifact);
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
        OutReason = ValidateMatch(E.Key, Query, AllowCommonFrontend, &E.Artifact);
        return kInvalidSlotIdx;
      }
    }
  }
  return kInvalidSlotIdx;
}

bool ColdFrontendReuseCache::Take(const ColdFrontendReuseKey& Key,
                                  ColdFrontendArtifact& OutArtifact,
                                  ReuseRejectReason& OutReason) {
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    return false;
  }

  const uint32_t Idx = FindBestCandidate(Key, OutReason);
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

bool ColdFrontendReuseCache::Peek(const ColdFrontendReuseKey& Key,
                                  ColdFrontendArtifact& OutArtifact,
                                  ReuseRejectReason& OutReason) const {
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    return false;
  }

  const uint32_t Idx = FindBestCandidate(Key, OutReason);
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
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    return false;
  }

  const uint32_t Idx = FindBestCandidate(Key, OutReason, true);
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

bool ColdFrontendReuseCache::PeekCommonFrontend(const ColdFrontendReuseKey& Key,
                                                ColdFrontendArtifact& OutArtifact,
                                                ReuseRejectReason& OutReason) const {
  if (!IsKeyWellFormed(Key)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    return false;
  }

  const uint32_t Idx = FindBestCandidate(Key, OutReason, true);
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
