// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"

#include <FEXCore/IR/IR.h>
#include <Interface/IR/IntrusiveIRList.h>

#include <cstring>
#include <limits>
#include <new>

namespace Wafex::GuestIR {
namespace {

struct SnapshotPayloadHeader {
  uint32_t Magic {0};
  uint32_t Version {0};
  uint32_t Flags {0}; // bit 0: WasPostRA, bit 1: HasTrailingPartialInsn
  uint32_t ProducerMaxInstructions {0};
  uint32_t DataSize {0};
  uint32_t ListSize {0};
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};
  uint32_t VerifiedSnapshotReads {0};
  uint32_t VerifiedMarkerCount {0};
};
static_assert(sizeof(SnapshotPayloadHeader) == 72U);

constexpr uint32_t kFlagWasPostRA = 1U << 0;
constexpr uint32_t kFlagHasTrailingPartialInsn = 1U << 1;
constexpr uint32_t kFlagMultiblockClosed = 1U << 2;

CapturedIRListSnapshot::AlignedBuffer AllocateAlignedCopy(const void* Src, size_t Size) {
  if (!Src || Size == 0U) {
    return {};
  }
  uint8_t* Raw = static_cast<uint8_t*>(
      ::operator new[](Size, std::align_val_t{CapturedIRListSnapshot::kBufferAlignment}, std::nothrow));
  if (!Raw) {
    return {};
  }
  std::memcpy(Raw, Src, Size);
  return CapturedIRListSnapshot::AlignedBuffer(Raw);
}

bool ValidateBufferGeometry(uintptr_t DataPtr, size_t DataSize,
                            uintptr_t ListPtr, size_t ListSize) noexcept {
  if (DataPtr == 0U || ListPtr == 0U) {
    return false;
  }
  if (DataSize == 0U || DataSize > CapturedIRListSnapshot::kMaxDataBytes) {
    return false;
  }
  if (ListSize < (sizeof(FEXCore::IR::OrderedNode) * 2U) ||
      ListSize > CapturedIRListSnapshot::kMaxListBytes) {
    return false;
  }
  if ((ListSize % sizeof(FEXCore::IR::OrderedNode)) != 0U) {
    return false;
  }
  if ((ListPtr % alignof(FEXCore::IR::OrderedNode)) != 0U) {
    return false;
  }
  if ((DataPtr % alignof(FEXCore::IR::IROp_Header)) != 0U) {
    return false;
  }
  return true;
}

} // namespace

bool CapturedIRListSnapshot::IsValid() const noexcept {
  return ValidateBufferGeometry(
      reinterpret_cast<uintptr_t>(Data.get()), DataSize,
      reinterpret_cast<uintptr_t>(ListData.get()), ListSize);
}

FEXCore::IR::IRListView CapturedIRListSnapshot::RestoreIRListView() const {
  return FEXCore::IR::IRListView(
      static_cast<void*>(Data.get()),
      static_cast<void*>(ListData.get()),
      DataSize,
      ListSize);
}

namespace {
bool EnsureAlignedCapacity(CapturedIRListSnapshot::AlignedBuffer& Buf,
                           size_t& Cap,
                           size_t Needed) noexcept {
  if (Buf && Cap >= Needed) {
    return true;
  }
  uint8_t* Raw = static_cast<uint8_t*>(
      ::operator new[](Needed, std::align_val_t{CapturedIRListSnapshot::kBufferAlignment}, std::nothrow));
  if (!Raw) {
    return false;
  }
  Buf.reset(Raw);
  Cap = Needed;
  return true;
}
} // namespace

bool CapturedIRListSnapshot::CaptureIRListViewInto(const FEXCore::IR::IRListView& IRView,
                                                   const ColdFrontendSnapshotMeta& Meta,
                                                   CapturedIRListSnapshot& OutSnapshot) {
  const uintptr_t SrcData = IRView.GetData();
  const size_t SrcDataSize = IRView.GetDataSize();
  const uintptr_t SrcList = IRView.GetListData();
  const size_t SrcListSize = IRView.GetListSize();

  if (!ValidateBufferGeometry(SrcData, SrcDataSize, SrcList, SrcListSize)) {
    return false;
  }
  const bool WasPostRA = IRView.PostRA();
  if (Meta.ProducerMaxInstructions != 0U &&
      (Meta.ProducerMaxInstructions != 32U || !WasPostRA ||
       !Meta.MultiblockClosed || Meta.HasTrailingPartialInsn ||
       Meta.DecodedInstructions == 0U || Meta.DecodedInstructions >= Meta.ProducerMaxInstructions)) {
    return false;
  }

  if (!EnsureAlignedCapacity(OutSnapshot.Data, OutSnapshot.DataCapacity, SrcDataSize) ||
      !EnsureAlignedCapacity(OutSnapshot.ListData, OutSnapshot.ListCapacity, SrcListSize)) {
    return false;
  }

  std::memcpy(OutSnapshot.Data.get(), reinterpret_cast<const void*>(SrcData), SrcDataSize);
  std::memcpy(OutSnapshot.ListData.get(), reinterpret_cast<const void*>(SrcList), SrcListSize);
  OutSnapshot.DataSize = SrcDataSize;
  OutSnapshot.ListSize = SrcListSize;
  OutSnapshot.WasPostRA = WasPostRA;
  OutSnapshot.DecodedInstructions = Meta.DecodedInstructions;
  OutSnapshot.DecodedBytes = Meta.DecodedBytes;
  OutSnapshot.ExactExceptionBoundaryPC = Meta.ExactExceptionBoundaryPC;
  OutSnapshot.PageAuthFlags = Meta.PageAuthFlags;
  OutSnapshot.HasTrailingPartialInsn = Meta.HasTrailingPartialInsn;
  OutSnapshot.CodePageEpoch = Meta.CodePageEpoch;
  OutSnapshot.SessionId = Meta.SessionId;
  OutSnapshot.VerifiedSnapshotReads = Meta.VerifiedSnapshotReads;
  OutSnapshot.VerifiedMarkerCount = Meta.VerifiedMarkerCount;
  OutSnapshot.MultiblockClosed = Meta.MultiblockClosed;
  OutSnapshot.ProducerMaxInstructions = Meta.ProducerMaxInstructions;
  return true;
}

bool CapturedIRListSnapshot::CaptureIRListView(const FEXCore::IR::IRListView& IRView,
                                               const ColdFrontendSnapshotMeta& Meta,
                                               CapturedIRListSnapshot& OutSnapshot) {
  CapturedIRListSnapshot Tmp;
  if (!CaptureIRListViewInto(IRView, Meta, Tmp)) {
    return false;
  }
  OutSnapshot = std::move(Tmp);
  return true;
}

bool CapturedIRListSnapshot::SerializePayload(std::vector<uint8_t>& OutPayload) const {
  if (!IsValid()) {
    return false;
  }
  SnapshotPayloadHeader Hdr {};
  Hdr.Magic = kPayloadMagic;
  Hdr.Version = kPayloadVersion;
  Hdr.ProducerMaxInstructions = ProducerMaxInstructions;
  Hdr.Flags = (WasPostRA ? kFlagWasPostRA : 0U) |
              (HasTrailingPartialInsn ? kFlagHasTrailingPartialInsn : 0U) |
              (MultiblockClosed ? kFlagMultiblockClosed : 0U);
  Hdr.DataSize = static_cast<uint32_t>(DataSize);
  Hdr.ListSize = static_cast<uint32_t>(ListSize);
  Hdr.DecodedInstructions = DecodedInstructions;
  Hdr.DecodedBytes = DecodedBytes;
  Hdr.ExactExceptionBoundaryPC = ExactExceptionBoundaryPC;
  Hdr.PageAuthFlags = PageAuthFlags;
  Hdr.CodePageEpoch = CodePageEpoch;
  Hdr.SessionId = SessionId;
  Hdr.VerifiedSnapshotReads = VerifiedSnapshotReads;
  Hdr.VerifiedMarkerCount = VerifiedMarkerCount;

  const size_t Total = sizeof(Hdr) + DataSize + ListSize;
  OutPayload.resize(Total);
  std::memcpy(OutPayload.data(), &Hdr, sizeof(Hdr));
  std::memcpy(OutPayload.data() + sizeof(Hdr), Data.get(), DataSize);
  std::memcpy(OutPayload.data() + sizeof(Hdr) + DataSize, ListData.get(), ListSize);
  return true;
}

bool CapturedIRListSnapshot::DeserializePayload(const std::vector<uint8_t>& Payload,
                                                CapturedIRListSnapshot& OutSnapshot) {
  if (Payload.size() < sizeof(SnapshotPayloadHeader)) {
    return false;
  }
  SnapshotPayloadHeader Hdr {};
  std::memcpy(&Hdr, Payload.data(), sizeof(Hdr));
  if (Hdr.Magic != kPayloadMagic || Hdr.Version != kPayloadVersion) {
    return false;
  }
  if ((Hdr.Flags & ~(kFlagWasPostRA | kFlagHasTrailingPartialInsn | kFlagMultiblockClosed)) != 0U) {
    return false;
  }
  if (Hdr.ProducerMaxInstructions != 0U &&
      (Hdr.ProducerMaxInstructions != 32U ||
       (Hdr.Flags & (kFlagWasPostRA | kFlagMultiblockClosed)) !=
           (kFlagWasPostRA | kFlagMultiblockClosed) ||
       (Hdr.Flags & kFlagHasTrailingPartialInsn) != 0U ||
       Hdr.DecodedInstructions == 0U || Hdr.DecodedInstructions >= Hdr.ProducerMaxInstructions)) {
    return false;
  }
  const size_t DataLen = static_cast<size_t>(Hdr.DataSize);
  const size_t ListLen = static_cast<size_t>(Hdr.ListSize);
  if (DataLen == 0U || DataLen > kMaxDataBytes ||
      ListLen < (sizeof(FEXCore::IR::OrderedNode) * 2U) || ListLen > kMaxListBytes ||
      (ListLen % sizeof(FEXCore::IR::OrderedNode)) != 0U) {
    return false;
  }
  if (Payload.size() != sizeof(Hdr) + DataLen + ListLen) {
    return false;
  }

  AlignedBuffer DataCopy = AllocateAlignedCopy(Payload.data() + sizeof(Hdr), DataLen);
  AlignedBuffer ListCopy = AllocateAlignedCopy(Payload.data() + sizeof(Hdr) + DataLen, ListLen);
  if (!DataCopy || !ListCopy) {
    return false;
  }

  CapturedIRListSnapshot Tmp;
  Tmp.Data = std::move(DataCopy);
  Tmp.DataSize = DataLen;
  Tmp.DataCapacity = DataLen;
  Tmp.ListData = std::move(ListCopy);
  Tmp.ListSize = ListLen;
  Tmp.ListCapacity = ListLen;
  Tmp.WasPostRA = (Hdr.Flags & kFlagWasPostRA) != 0U;
  Tmp.HasTrailingPartialInsn = (Hdr.Flags & kFlagHasTrailingPartialInsn) != 0U;
  Tmp.MultiblockClosed = (Hdr.Flags & kFlagMultiblockClosed) != 0U;
  Tmp.ProducerMaxInstructions = Hdr.ProducerMaxInstructions;
  Tmp.DecodedInstructions = Hdr.DecodedInstructions;
  Tmp.DecodedBytes = Hdr.DecodedBytes;
  Tmp.ExactExceptionBoundaryPC = Hdr.ExactExceptionBoundaryPC;
  Tmp.PageAuthFlags = Hdr.PageAuthFlags;
  Tmp.CodePageEpoch = Hdr.CodePageEpoch;
  Tmp.SessionId = Hdr.SessionId;
  Tmp.VerifiedSnapshotReads = Hdr.VerifiedSnapshotReads;
  Tmp.VerifiedMarkerCount = Hdr.VerifiedMarkerCount;

  // Verify the restored IR header agrees with the recorded WasPostRA bit
  // so callers can never relabel Pre-RA IR as Post-RA or vice versa.
  if (!Tmp.IsValid()) {
    return false;
  }
  const auto Restored = Tmp.RestoreIRListView();
  if (Restored.GetHeader() == nullptr || Restored.PostRA() != Tmp.WasPostRA) {
    return false;
  }

  OutSnapshot = std::move(Tmp);
  return true;
}

bool CapturedIRListSnapshot::IsIRViewMultiblockClosed(const FEXCore::IR::IRListView& IRView,
                                                      uint64_t BasePC,
                                                      size_t CodeSize,
                                                      bool HasPage2) noexcept {
  (void)BasePC;
  if (HasPage2 || CodeSize == 0U) {
    return false;
  }
  // Direct numeric jumps/calls and syscalls are lowered differently under
  // Multiblock=true vs false even when jumping past a 4 KiB page. Reuse the
  // exact terminal-exit predicate (Return or truly indirect dynamic jump).
  return IsTerminalExitForBudgetProof(IRView);
}

bool CapturedIRListSnapshot::IsTerminalExitForBudgetProof(
    const FEXCore::IR::IRListView& IRView) noexcept {
  if (IRView.GetHeader() == nullptr) {
    return false;
  }
  size_t BlockCount = 0;
  size_t ExitCount = 0;
  bool HasTerminal = false;
  for (auto [BlockNode, BlockHeader] : IRView.GetBlocks()) {
    (void)BlockHeader;
    ++BlockCount;
    if (BlockCount > 1U) {
      return false;
    }
    for (auto [Node, Op] : IRView.GetCode(BlockNode)) {
      if (!Op || Op->Op == FEXCore::IR::IROps::OP_DUMMY ||
          Op->Op == FEXCore::IR::IROps::OP_CONDJUMP ||
          Op->Op == FEXCore::IR::IROps::OP_JUMP ||
          Op->Op == FEXCore::IR::IROps::OP_SYSCALL ||
          Op->Op == FEXCore::IR::IROps::OP_WASMSYSCALL) {
        return false;
      }
      if (Op->Op != FEXCore::IR::IROps::OP_EXITFUNCTION) {
        continue;
      }
      ++ExitCount;
      if (ExitCount > 1U) {
        return false;
      }
      const auto* Exit = IRView.GetOp<FEXCore::IR::IROp_ExitFunction>(Node);
      if (!Exit || Exit->NewRIP.IsInvalid() || !Exit->CallReturnBlock.IsInvalid()) {
        return false;
      }
      if (Exit->Hint == FEXCore::IR::BranchHint::Return) {
        HasTerminal = true;
        continue;
      }
      // Indirect BranchHint::Call (e.g. call *%rax, call *(%rdi), call *disp(%rip))
      // is empirically bit-exact across (32,mb=false) vs (64,mb=true,tc=true) and
      // never matches FindDirectCall (0xe8 only); direct constant targets are
      // strictly rejected below.
      if (Exit->Hint != FEXCore::IR::BranchHint::None &&
          Exit->Hint != FEXCore::IR::BranchHint::Call) {
        return false;
      }
      FEXCore::IR::OrderedNodeWrapper Ref = Exit->NewRIP;
      const FEXCore::IR::IROp_Header* Target = nullptr;
      for (int Hop = 0; Hop < 8; ++Hop) {
        if (Ref.IsInvalid()) {
          return false;
        }
        if (Ref.IsImmediate()) {
          if (!IRView.PostRA()) {
            return false;
          }
          HasTerminal = true;
          break;
        }
        Target = IRView.GetOp<FEXCore::IR::IROp_Header>(Ref);
        if (!Target) {
          return false;
        }
        if (Target->Op == FEXCore::IR::IROps::OP_COPY) {
          Ref = IRView.GetOp<FEXCore::IR::IROp_Copy>(Ref)->Source;
          continue;
        }
        switch (Target->Op) {
        case FEXCore::IR::IROps::OP_LOADREGISTER:
        case FEXCore::IR::IROps::OP_LOADCONTEXT:
        case FEXCore::IR::IROps::OP_ALLOCATEGPR:
        case FEXCore::IR::IROps::OP_LOADMEM:
        case FEXCore::IR::IROps::OP_LOADMEMTSO:
        case FEXCore::IR::IROps::OP_WASMLOADMEM:
        case FEXCore::IR::IROps::OP_WASMLOADMEMTSO:
        case FEXCore::IR::IROps::OP_POP:
          HasTerminal = true;
          break;
        default:
          return false;
        }
        break;
      }
    }
  }
  return BlockCount == 1U && ExitCount == 1U && HasTerminal;
}

bool CapturedIRListSnapshot::CaptureToArtifact(const FEXCore::IR::IRListView& IRView,
                                               const ColdFrontendSnapshotMeta& Meta,
                                               ColdFrontendArtifact& OutArtifact) {
  CapturedIRListSnapshot Snap;
  if (!CaptureIRListView(IRView, Meta, Snap)) {
    return false;
  }
  std::vector<uint8_t> Payload;
  if (!Snap.SerializePayload(Payload)) {
    return false;
  }
  OutArtifact.DecodedInstructions = Snap.DecodedInstructions;
  OutArtifact.DecodedBytes = Snap.DecodedBytes;
  OutArtifact.ExactExceptionBoundaryPC = Snap.ExactExceptionBoundaryPC;
  OutArtifact.PageAuthFlags = Snap.PageAuthFlags;
  OutArtifact.HasTrailingPartialInsn = Snap.HasTrailingPartialInsn;
  OutArtifact.WasPostRA = Snap.WasPostRA;
  OutArtifact.MultiblockClosed = Snap.MultiblockClosed;
  OutArtifact.ProducerMaxInstructions = Snap.ProducerMaxInstructions;
  OutArtifact.Payload = std::move(Payload);
  return true;
}

bool CapturedIRListSnapshot::RestoreFromArtifact(const ColdFrontendArtifact& Artifact,
                                                 CapturedIRListSnapshot& OutSnapshot) {
  CapturedIRListSnapshot Tmp;
  if (!DeserializePayload(Artifact.Payload, Tmp)) {
    return false;
  }
  if (Tmp.WasPostRA != Artifact.WasPostRA ||
      Tmp.MultiblockClosed != Artifact.MultiblockClosed ||
      Tmp.ProducerMaxInstructions != Artifact.ProducerMaxInstructions ||
      Tmp.PageAuthFlags != Artifact.PageAuthFlags ||
      Tmp.DecodedInstructions != Artifact.DecodedInstructions ||
      Tmp.DecodedBytes != Artifact.DecodedBytes ||
      Tmp.ExactExceptionBoundaryPC != Artifact.ExactExceptionBoundaryPC ||
      Tmp.HasTrailingPartialInsn != Artifact.HasTrailingPartialInsn) {
    return false;
  }
  OutSnapshot = std::move(Tmp);
  return true;
}

ColdProbeFallbackReuseSession::ColdProbeFallbackReuseSession(size_t MaxEntries) noexcept
    : MaxEntries_(MaxEntries) {}

void ColdProbeFallbackReuseSession::RecordReject(ReuseRejectReason Reason) noexcept {
  switch (Reason) {
  case ReuseRejectReason::None: return;
  case ReuseRejectReason::CacheMiss: ++CacheStats_.Misses; return;
  case ReuseRejectReason::SessionMismatch: ++CacheStats_.RejectSession; return;
  case ReuseRejectReason::ArchMismatch: ++CacheStats_.RejectArch; return;
  case ReuseRejectReason::MultiblockMismatch: ++CacheStats_.RejectMultiblock; return;
  case ReuseRejectReason::BoundaryMismatch: ++CacheStats_.RejectBoundary; return;
  case ReuseRejectReason::OptionsMismatch: ++CacheStats_.RejectOptions; return;
  case ReuseRejectReason::PageAuthMismatch: ++CacheStats_.RejectPageAuth; return;
  case ReuseRejectReason::EpochMismatch: ++CacheStats_.RejectEpoch; return;
  case ReuseRejectReason::BytesMismatch: ++CacheStats_.RejectBytes; return;
  }
}

bool ColdProbeFallbackReuseSession::HasEntryForGuestPC(uint64_t EntryPC) const noexcept {
  if (Entries_.empty()) {
    return false;
  }
  const uint32_t Bit = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
  return ((PcBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL;
}

void ColdProbeFallbackReuseSession::SetPcBloomBit(uint64_t EntryPC) noexcept {
  const uint32_t Bit = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
  PcBloom_[Bit >> 6] |= (1ULL << (Bit & 63U));
}

void ColdProbeFallbackReuseSession::RebuildPcBloom() noexcept {
  for (auto& W : PcBloom_) {
    W = 0ULL;
  }
  for (const auto& E : Entries_) {
    SetPcBloomBit(E.Key.EntryPC);
  }
}

void ColdProbeFallbackReuseSession::ClearAndRecycleNoBloom(SlotList::iterator It) noexcept {
  It->Key.GuestBytes.clear();
  It->MetaView = {};
  It->Snapshot.DataSize = 0;
  It->Snapshot.ListSize = 0;
  It->Snapshot.WasPostRA = false;
  It->Snapshot.MultiblockClosed = false;
  It->Snapshot.ProducerMaxInstructions = 0;
  FreeSlots_.splice(FreeSlots_.begin(), Entries_, It);
}

void ColdProbeFallbackReuseSession::ClearAndRecycle(SlotList::iterator It) noexcept {
  ClearAndRecycleNoBloom(It);
  RebuildPcBloom();
}

ColdProbeFallbackReuseSession::SlotList::const_iterator
ColdProbeFallbackReuseSession::FindBestCandidate(const ColdFrontendReuseKey& Query,
                                                 ReuseRejectReason& OutReason,
                                                 bool AllowCommonFrontend) const noexcept {
  OutReason = ReuseRejectReason::CacheMiss;
  if (Entries_.empty() || (!HasEntryForGuestPC(Query.EntryPC) && !HasEntryForGuestPC(Query.BasePC))) {
    return Entries_.end();
  }
  bool SawSameSessionMismatch = false;
  ReuseRejectReason SameSessionReason = ReuseRejectReason::CacheMiss;
  for (auto It = Entries_.cbegin(); It != Entries_.cend(); ++It) {
    if (It->Key.SessionId != Query.SessionId) {
      continue;
    }
    const ReuseRejectReason Reason = ColdFrontendReuseCache::ValidateMatch(
        It->Key, Query, AllowCommonFrontend, &It->MetaView);
    if (Reason == ReuseRejectReason::None) {
      OutReason = ReuseRejectReason::None;
      return It;
    }
    if (!SawSameSessionMismatch &&
        (It->Key.EntryPC == Query.EntryPC || It->Key.BasePC == Query.BasePC)) {
      SawSameSessionMismatch = true;
      SameSessionReason = Reason;
    }
  }
  if (SawSameSessionMismatch) {
    OutReason = SameSessionReason;
    return Entries_.end();
  }
  for (auto It = Entries_.cbegin(); It != Entries_.cend(); ++It) {
    if (It->Key.EntryPC == Query.EntryPC) {
      OutReason = ColdFrontendReuseCache::ValidateMatch(
          It->Key, Query, AllowCommonFrontend, &It->MetaView);
      return Entries_.end();
    }
  }
  return Entries_.end();
}

bool ColdProbeFallbackReuseSession::RecordDeclinedColdProbe(
    const ColdFrontendReuseKey& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta) {
  if (MaxEntries_ == 0U ||
      Key.RegionKind != FrontendRegionKind::SingleBlockColdProbe ||
      Key.EnableMultiblock) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  // Zero-copy fast-path filter: reject non-BudgetProof-eligible probes on
  // cheap scalar flags BEFORE key validation, IR memcpy, GuestBytes copy,
  // or LRU eviction.
  if (StoreOnlyBudgetProofEligible_ &&
      !(Key.MultiblockClosed &&
        !Key.HasPage2 &&
        !Key.Compat32 &&
        !Key.TrapFlagOrSingleStep &&
        Key.MaxInstructions == 32U &&
        Key.EntryPC == Key.BasePC &&
        Key.RegionCodeSize > 0U &&
        Key.RegionCodeSize <= 4096ULL - (Key.EntryPC & 4095ULL) &&
        Key.RegionCodeSize <= std::numeric_limits<uint64_t>::max() - Key.EntryPC &&
        Key.DecodedBytes == Key.RegionCodeSize &&
        Meta.ProducerMaxInstructions == 32U &&
        Key.BudgetContextSafe &&
        !Meta.HasTrailingPartialInsn &&
        Meta.DecodedInstructions > 0U &&
        Meta.DecodedInstructions < 32U)) {
    ++SessionStats_.ProducerSkippedIneligible;
    return false;
  }
  if (!ColdFrontendReuseCache::IsKeyWellFormed(Key) ||
      Meta.PageAuthFlags != Key.PageAuthFlags ||
      Meta.CodePageEpoch != Key.CodePageEpoch ||
      Meta.SessionId != Key.SessionId ||
      Meta.DecodedBytes != Key.DecodedBytes ||
      Meta.MultiblockClosed != Key.MultiblockClosed ||
      (Meta.ProducerMaxInstructions != 0U &&
       (Meta.ProducerMaxInstructions != Key.MaxInstructions || !Key.BudgetContextSafe))) {
    ++SessionStats_.ProducerRejects;
    return false;
  }

  // Reuse an existing matching slot, or recycle a free/LRU slot so steady-state
  // declined cold probes do ONE memcpy per buffer and ZERO serialization/alloc churn.
  SlotList::iterator Target = Entries_.end();
  bool ReplacingExisting = false;
  for (auto It = Entries_.begin(); It != Entries_.end(); ++It) {
    if (It->Key.EntryPC == Key.EntryPC &&
        It->Key.BasePC == Key.BasePC &&
        It->Key.SessionId == Key.SessionId &&
        It->Key.RegionKind == Key.RegionKind) {
      Target = It;
      ReplacingExisting = true;
      break;
    }
  }
  bool Evicted = false;
  if (Target == Entries_.end()) {
    if (Entries_.size() >= MaxEntries_) {
      Target = std::prev(Entries_.end());
      ++CacheStats_.Evictions;
      Evicted = true;
      Entries_.splice(Entries_.begin(), Entries_, Target);
    } else if (!FreeSlots_.empty()) {
      Target = FreeSlots_.begin();
      Entries_.splice(Entries_.begin(), FreeSlots_, Target);
    } else {
      Entries_.emplace_front();
      Target = Entries_.begin();
    }
  } else if (Target != Entries_.begin()) {
    Entries_.splice(Entries_.begin(), Entries_, Target);
  }

  if (!CapturedIRListSnapshot::CaptureIRListViewInto(IRView, Meta, Target->Snapshot)) {
    ClearAndRecycle(Target);
    ++SessionStats_.ProducerRejects;
    return false;
  }

  // Preserve GuestBytes vector capacity across recycled slots.
  auto SavedBytes = std::move(Target->Key.GuestBytes);
  Target->Key = Key;
  SavedBytes.assign(Key.GuestBytes.begin(), Key.GuestBytes.end());
  Target->Key.GuestBytes = std::move(SavedBytes);

  Target->MetaView.DecodedInstructions = Target->Snapshot.DecodedInstructions;
  Target->MetaView.DecodedBytes = Target->Snapshot.DecodedBytes;
  Target->MetaView.ExactExceptionBoundaryPC = Target->Snapshot.ExactExceptionBoundaryPC;
  Target->MetaView.PageAuthFlags = Target->Snapshot.PageAuthFlags;
  Target->MetaView.HasTrailingPartialInsn = Target->Snapshot.HasTrailingPartialInsn;
  Target->MetaView.WasPostRA = Target->Snapshot.WasPostRA;
  Target->MetaView.MultiblockClosed = Target->Snapshot.MultiblockClosed;
  Target->MetaView.ProducerMaxInstructions = Target->Snapshot.ProducerMaxInstructions;
  Target->MetaView.Payload.clear();

  if (Evicted) {
    RebuildPcBloom();
  } else if (!ReplacingExisting) {
    SetPcBloomBit(Key.EntryPC);
  }
  ++SessionStats_.ProducerStores;
  return true;
}

bool ColdProbeFallbackReuseSession::TryConsumeImpl(
    const ColdFrontendReuseKey& QueryKey,
    bool AllowCommonFrontend,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  if (!ColdFrontendReuseCache::IsKeyWellFormed(QueryKey)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  if (!HasEntryForGuestPC(QueryKey.EntryPC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerMisses;
    return false;
  }
  const auto ConstIt = FindBestCandidate(QueryKey, OutReason, AllowCommonFrontend);
  if (ConstIt == Entries_.cend()) {
    RecordReject(OutReason);
    if (OutReason == ReuseRejectReason::CacheMiss) {
      ++SessionStats_.ConsumerMisses;
    } else {
      ++SessionStats_.ConsumerRejects;
    }
    return false;
  }
  auto It = Entries_.begin();
  std::advance(It, std::distance(Entries_.cbegin(), ConstIt));
  if (!It->Snapshot.IsValid()) {
    ClearAndRecycle(It);
    OutReason = ReuseRejectReason::BytesMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  const auto& S = It->Snapshot;
  OutMeta.DecodedInstructions = S.DecodedInstructions;
  OutMeta.DecodedBytes = S.DecodedBytes;
  OutMeta.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
  OutMeta.PageAuthFlags = S.PageAuthFlags;
  OutMeta.HasTrailingPartialInsn = S.HasTrailingPartialInsn;
  OutMeta.CodePageEpoch = S.CodePageEpoch;
  OutMeta.SessionId = S.SessionId;
  OutMeta.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
  OutMeta.VerifiedMarkerCount = S.VerifiedMarkerCount;
  OutMeta.MultiblockClosed = S.MultiblockClosed;
  OutMeta.ProducerMaxInstructions = S.ProducerMaxInstructions;

  // Swap caller's OutSnapshot with the slot so repeated consumers recycle
  // aligned Data/ListData buffers with zero malloc/free churn.
  std::swap(OutSnapshot, It->Snapshot);
  ClearAndRecycle(It);

  OutReason = ReuseRejectReason::None;
  ++CacheStats_.Hits;
  ++SessionStats_.ConsumerHits;
  return true;
}

bool ColdProbeFallbackReuseSession::TryConsumeForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  return TryConsumeImpl(QueryKey, false, OutSnapshot, OutMeta, OutReason);
}

bool ColdProbeFallbackReuseSession::TryConsumeCommonFrontendForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  return TryConsumeImpl(QueryKey, true, OutSnapshot, OutMeta, OutReason);
}

size_t ColdProbeFallbackReuseSession::InvalidateAll() noexcept {
  size_t Removed = 0;
  while (!Entries_.empty()) {
    ClearAndRecycleNoBloom(Entries_.begin());
    ++Removed;
  }
  if (Removed > 0U) {
    RebuildPcBloom();
  }
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPC(uint64_t PC) noexcept {
  size_t Removed = 0;
  for (auto It = Entries_.begin(); It != Entries_.end();) {
    const auto& K = It->Key;
    const bool Match =
        (K.EntryPC == PC) ||
        ColdFrontendReuseCache::PointInRange(PC, K.BasePC, K.RegionCodeSize) ||
        (K.HasPage2 && ColdFrontendReuseCache::PointInRange(PC, K.Page2Base, K.Page2Size));
    if (Match) {
      auto Next = std::next(It);
      ClearAndRecycleNoBloom(It);
      It = Next;
      ++Removed;
    } else {
      ++It;
    }
  }
  if (Removed > 0U) {
    RebuildPcBloom();
  }
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL) {
    return 0;
  }
  size_t Removed = 0;
  for (auto It = Entries_.begin(); It != Entries_.end();) {
    const auto& K = It->Key;
    const bool Match =
        ColdFrontendReuseCache::PointInRange(K.EntryPC, Base, Size) ||
        ColdFrontendReuseCache::RangesOverlap(K.BasePC, K.RegionCodeSize, Base, Size) ||
        (K.HasPage2 && ColdFrontendReuseCache::RangesOverlap(K.Page2Base, K.Page2Size, Base, Size));
    if (Match) {
      auto Next = std::next(It);
      ClearAndRecycleNoBloom(It);
      It = Next;
      ++Removed;
    } else {
      ++It;
    }
  }
  if (Removed > 0U) {
    RebuildPcBloom();
  }
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept {
  size_t Removed = 0;
  for (auto It = Entries_.begin(); It != Entries_.end();) {
    if (It->Key.CodePageEpoch < MinEpoch) {
      auto Next = std::next(It);
      ClearAndRecycleNoBloom(It);
      It = Next;
      ++Removed;
    } else {
      ++It;
    }
  }
  if (Removed > 0U) {
    RebuildPcBloom();
  }
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateSession(uint64_t SessionId) noexcept {
  size_t Removed = 0;
  for (auto It = Entries_.begin(); It != Entries_.end();) {
    if (It->Key.SessionId == SessionId) {
      auto Next = std::next(It);
      ClearAndRecycleNoBloom(It);
      It = Next;
      ++Removed;
    } else {
      ++It;
    }
  }
  if (Removed > 0U) {
    RebuildPcBloom();
  }
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

} // namespace Wafex::GuestIR
