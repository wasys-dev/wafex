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

bool CapturedIRListSnapshot::CaptureIRListView(const FEXCore::IR::IRListView& IRView,
                                               const ColdFrontendSnapshotMeta& Meta,
                                               CapturedIRListSnapshot& OutSnapshot) {
  const uintptr_t SrcData = IRView.GetData();
  const size_t SrcDataSize = IRView.GetDataSize();
  const uintptr_t SrcList = IRView.GetListData();
  const size_t SrcListSize = IRView.GetListSize();

  if (!ValidateBufferGeometry(SrcData, SrcDataSize, SrcList, SrcListSize)) {
    return false;
  }

  AlignedBuffer DataCopy = AllocateAlignedCopy(reinterpret_cast<const void*>(SrcData), SrcDataSize);
  AlignedBuffer ListCopy = AllocateAlignedCopy(reinterpret_cast<const void*>(SrcList), SrcListSize);
  if (!DataCopy || !ListCopy) {
    return false;
  }

  CapturedIRListSnapshot Tmp;
  Tmp.Data = std::move(DataCopy);
  Tmp.DataSize = SrcDataSize;
  Tmp.ListData = std::move(ListCopy);
  Tmp.ListSize = SrcListSize;
  Tmp.WasPostRA = IRView.PostRA();
  Tmp.DecodedInstructions = Meta.DecodedInstructions;
  Tmp.DecodedBytes = Meta.DecodedBytes;
  Tmp.ExactExceptionBoundaryPC = Meta.ExactExceptionBoundaryPC;
  Tmp.PageAuthFlags = Meta.PageAuthFlags;
  Tmp.HasTrailingPartialInsn = Meta.HasTrailingPartialInsn;
  Tmp.CodePageEpoch = Meta.CodePageEpoch;
  Tmp.SessionId = Meta.SessionId;
  Tmp.VerifiedSnapshotReads = Meta.VerifiedSnapshotReads;
  Tmp.VerifiedMarkerCount = Meta.VerifiedMarkerCount;
  Tmp.MultiblockClosed = Meta.MultiblockClosed;
  Tmp.ProducerMaxInstructions = Meta.ProducerMaxInstructions;
  if (Tmp.ProducerMaxInstructions != 0U &&
      (Tmp.ProducerMaxInstructions != 32U || !Tmp.WasPostRA ||
       !Tmp.MultiblockClosed || Tmp.HasTrailingPartialInsn ||
       Tmp.DecodedInstructions == 0U || Tmp.DecodedInstructions >= Tmp.ProducerMaxInstructions)) {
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
  Tmp.ListData = std::move(ListCopy);
  Tmp.ListSize = ListLen;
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

namespace {
bool PointInRegionClosed(uint64_t Point, uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL) {
    return false;
  }
  const uint64_t Max = std::numeric_limits<uint64_t>::max();
  const uint64_t End = ((Size - 1ULL) > (Max - Base)) ? Max : (Base + (Size - 1ULL));
  return Point >= Base && Point <= End;
}
} // namespace

bool CapturedIRListSnapshot::IsIRViewMultiblockClosed(const FEXCore::IR::IRListView& IRView,
                                                      uint64_t BasePC,
                                                      size_t CodeSize,
                                                      bool HasPage2) noexcept {
  if (HasPage2 || CodeSize == 0U || IRView.GetHeader() == nullptr) {
    return false;
  }

  const uint64_t RegionSize = static_cast<uint64_t>(CodeSize);
  size_t BlockCount = 0;
  size_t BodyOpCount = 0;
  size_t ExitCount = 0;
  bool ClosedExit = false;

  for (auto [BlockNode, BlockHeader] : IRView.GetBlocks()) {
    (void)BlockHeader;
    ++BlockCount;
    if (BlockCount > 1U) {
      return false;
    }
    for (auto [Node, Header] : IRView.GetCode(BlockNode)) {
      if (!Header || Header->Op == FEXCore::IR::IROps::OP_DUMMY) {
        return false;
      }
      if (Header->Op != FEXCore::IR::IROps::OP_BEGINBLOCK &&
          Header->Op != FEXCore::IR::IROps::OP_ENDBLOCK) {
        ++BodyOpCount;
      }
      switch (Header->Op) {
      case FEXCore::IR::IROps::OP_CONDJUMP:
      case FEXCore::IR::IROps::OP_JUMP:
        return false;
      case FEXCore::IR::IROps::OP_SYSCALL:
      case FEXCore::IR::IROps::OP_WASMSYSCALL:
        // Multiblock=true changes IR lowering around syscall; never treat as closed.
        return false;
      case FEXCore::IR::IROps::OP_EXITFUNCTION: {
        ++ExitCount;
        if (ExitCount > 1U) {
          return false;
        }
        const auto* Exit = IRView.GetOp<FEXCore::IR::IROp_ExitFunction>(Node);
        if (!Exit || Exit->NewRIP.IsInvalid()) {
          return false;
        }
        if (Exit->Hint == FEXCore::IR::BranchHint::Return) {
          ClosedExit = true;
          break;
        }
        // Call exits with an inlined CallReturnBlock or targeting inside
        // [BasePC, BasePC + CodeSize) are NOT closed under multiblock.
        if (Exit->Hint == FEXCore::IR::BranchHint::Call &&
            !Exit->CallReturnBlock.IsInvalid()) {
          return false;
        }
        FEXCore::IR::OrderedNodeWrapper TargetRef = Exit->NewRIP;
        const FEXCore::IR::IROp_Header* RipHdr = nullptr;
        bool IndirectPhysReg = false;
        for (int Hop = 0; Hop < 8; ++Hop) {
          if (TargetRef.IsInvalid()) {
            return false;
          }
          if (TargetRef.IsImmediate()) {
            // In Post-RA IR, an immediate Exit->NewRIP encodes a physical SRA
            // register (e.g. jmp *%rax / call *%rax), never a constant target.
            if (!IRView.PostRA()) {
              return false;
            }
            IndirectPhysReg = true;
            break;
          }
          RipHdr = IRView.GetOp<FEXCore::IR::IROp_Header>(TargetRef);
          if (!RipHdr) {
            return false;
          }
          if (RipHdr->Op == FEXCore::IR::IROps::OP_COPY) {
            TargetRef = IRView.GetOp<FEXCore::IR::IROp_Copy>(TargetRef)->Source;
            continue;
          }
          break;
        }
        if (IndirectPhysReg) {
          ClosedExit = true;
          break;
        }
        if (!RipHdr || RipHdr->Op == FEXCore::IR::IROps::OP_COPY) {
          return false;
        }
        switch (RipHdr->Op) {
        case FEXCore::IR::IROps::OP_INLINECONSTANT: {
          const uint64_t Target = static_cast<uint64_t>(
              IRView.GetOp<FEXCore::IR::IROp_InlineConstant>(TargetRef)->Constant);
          ClosedExit = !PointInRegionClosed(Target, BasePC, RegionSize);
          break;
        }
        case FEXCore::IR::IROps::OP_CONSTANT: {
          const uint64_t Target = static_cast<uint64_t>(
              IRView.GetOp<FEXCore::IR::IROp_Constant>(TargetRef)->Constant);
          ClosedExit = !PointInRegionClosed(Target, BasePC, RegionSize);
          break;
        }
        case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET: {
          const int64_t SOff = static_cast<int64_t>(
              IRView.GetOp<FEXCore::IR::IROp_InlineEntrypointOffset>(TargetRef)->Offset);
          if (SOff < 0 || static_cast<uint64_t>(SOff) > (std::numeric_limits<uint64_t>::max() - BasePC)) {
            return false;
          }
          ClosedExit = !PointInRegionClosed(BasePC + static_cast<uint64_t>(SOff), BasePC, RegionSize);
          break;
        }
        case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET: {
          const int64_t SOff = static_cast<int64_t>(
              IRView.GetOp<FEXCore::IR::IROp_EntrypointOffset>(TargetRef)->Offset);
          if (SOff < 0 || static_cast<uint64_t>(SOff) > (std::numeric_limits<uint64_t>::max() - BasePC)) {
            return false;
          }
          ClosedExit = !PointInRegionClosed(BasePC + static_cast<uint64_t>(SOff), BasePC, RegionSize);
          break;
        }
        case FEXCore::IR::IROps::OP_LOADCONTEXT:
        case FEXCore::IR::IROps::OP_LOADREGISTER:
        case FEXCore::IR::IROps::OP_ALLOCATEGPR:
        case FEXCore::IR::IROps::OP_LOADMEM:
        case FEXCore::IR::IROps::OP_LOADMEMTSO:
        case FEXCore::IR::IROps::OP_WASMLOADMEM:
        case FEXCore::IR::IROps::OP_WASMLOADMEMTSO:
          ClosedExit = true;
          break;
        default:
          return false;
        }
        break;
      }
      default:
        break;
      }
    }
  }

  return (BlockCount == 1U) && (BodyOpCount > 0U) && (ExitCount == 1U) && ClosedExit;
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
      if (Exit->Hint != FEXCore::IR::BranchHint::None) {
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
    : Cache_(MaxEntries) {}

bool ColdProbeFallbackReuseSession::RecordDeclinedColdProbe(
    const ColdFrontendReuseKey& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta) {
  if (Key.RegionKind != FrontendRegionKind::SingleBlockColdProbe || Key.EnableMultiblock) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  if (Meta.PageAuthFlags != Key.PageAuthFlags ||
      Meta.CodePageEpoch != Key.CodePageEpoch ||
      Meta.SessionId != Key.SessionId ||
      Meta.DecodedBytes != Key.DecodedBytes ||
      Meta.MultiblockClosed != Key.MultiblockClosed ||
      (Meta.ProducerMaxInstructions != 0U &&
       (Meta.ProducerMaxInstructions != Key.MaxInstructions || !Key.BudgetContextSafe))) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  ColdFrontendArtifact Art {};
  if (!CapturedIRListSnapshot::CaptureToArtifact(IRView, Meta, Art) ||
      !Cache_.Store(Key, Art)) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  ++SessionStats_.ProducerStores;
  return true;
}

bool ColdProbeFallbackReuseSession::TryConsumeForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  ColdFrontendArtifact Art {};
  if (!Cache_.Take(QueryKey, Art, OutReason)) {
    if (OutReason == ReuseRejectReason::CacheMiss) {
      ++SessionStats_.ConsumerMisses;
    } else {
      ++SessionStats_.ConsumerRejects;
    }
    return false;
  }
  CapturedIRListSnapshot Tmp;
  if (!CapturedIRListSnapshot::RestoreFromArtifact(Art, Tmp)) {
    OutReason = ReuseRejectReason::BytesMismatch;
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  OutMeta.DecodedInstructions = Tmp.DecodedInstructions;
  OutMeta.DecodedBytes = Tmp.DecodedBytes;
  OutMeta.ExactExceptionBoundaryPC = Tmp.ExactExceptionBoundaryPC;
  OutMeta.PageAuthFlags = Tmp.PageAuthFlags;
  OutMeta.HasTrailingPartialInsn = Tmp.HasTrailingPartialInsn;
  OutMeta.CodePageEpoch = Tmp.CodePageEpoch;
  OutMeta.SessionId = Tmp.SessionId;
  OutMeta.VerifiedSnapshotReads = Tmp.VerifiedSnapshotReads;
  OutMeta.VerifiedMarkerCount = Tmp.VerifiedMarkerCount;
  OutMeta.MultiblockClosed = Tmp.MultiblockClosed;
  OutMeta.ProducerMaxInstructions = Tmp.ProducerMaxInstructions;
  OutSnapshot = std::move(Tmp);
  OutReason = ReuseRejectReason::None;
  ++SessionStats_.ConsumerHits;
  return true;
}

bool ColdProbeFallbackReuseSession::TryConsumeCommonFrontendForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  ColdFrontendArtifact Art {};
  if (!Cache_.TakeCommonFrontend(QueryKey, Art, OutReason)) {
    if (OutReason == ReuseRejectReason::CacheMiss) {
      ++SessionStats_.ConsumerMisses;
    } else {
      ++SessionStats_.ConsumerRejects;
    }
    return false;
  }
  CapturedIRListSnapshot Tmp;
  if (!CapturedIRListSnapshot::RestoreFromArtifact(Art, Tmp)) {
    OutReason = ReuseRejectReason::BytesMismatch;
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  OutMeta.DecodedInstructions = Tmp.DecodedInstructions;
  OutMeta.DecodedBytes = Tmp.DecodedBytes;
  OutMeta.ExactExceptionBoundaryPC = Tmp.ExactExceptionBoundaryPC;
  OutMeta.PageAuthFlags = Tmp.PageAuthFlags;
  OutMeta.HasTrailingPartialInsn = Tmp.HasTrailingPartialInsn;
  OutMeta.CodePageEpoch = Tmp.CodePageEpoch;
  OutMeta.SessionId = Tmp.SessionId;
  OutMeta.VerifiedSnapshotReads = Tmp.VerifiedSnapshotReads;
  OutMeta.VerifiedMarkerCount = Tmp.VerifiedMarkerCount;
  OutMeta.MultiblockClosed = Tmp.MultiblockClosed;
  OutMeta.ProducerMaxInstructions = Tmp.ProducerMaxInstructions;
  OutSnapshot = std::move(Tmp);
  OutReason = ReuseRejectReason::None;
  ++SessionStats_.ConsumerHits;
  return true;
}

size_t ColdProbeFallbackReuseSession::InvalidateAll() noexcept {
  const size_t Removed = Cache_.InvalidateAll();
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPC(uint64_t PC) noexcept {
  const size_t Removed = Cache_.InvalidateByPC(PC);
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept {
  const size_t Removed = Cache_.InvalidateByPageRange(Base, Size);
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept {
  const size_t Removed = Cache_.InvalidateBeforeEpoch(MinEpoch);
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateSession(uint64_t SessionId) noexcept {
  const size_t Removed = Cache_.InvalidateSession(SessionId);
  SessionStats_.Invalidations += Removed;
  return Removed;
}

} // namespace Wafex::GuestIR
