// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"

#include "Interface/Core/Frontend.h"
#include <FEXCore/IR/IR.h>
#include <Interface/IR/IntrusiveIRList.h>
#include <Interface/IR/RegisterAllocationData.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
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

ExactDecodedPageSpans ComputeExactDecodedPageSpans(
    const FEXCore::Frontend::Decoder* Decoder,
    uint64_t Page1BasePC,
    size_t Page1Size,
    bool HasPage2,
    uint64_t Page2BasePC,
    size_t Page2Size,
    bool HasTrailingPartialInsn) noexcept {
  auto FailClosed = [&]() noexcept {
    ExactDecodedPageSpans Out {};
    Out.Sound = false;
    Out.Page1Offset = 0U;
    Out.Page1SpanBytes = (Page1Size <= std::numeric_limits<uint32_t>::max())
                             ? static_cast<uint32_t>(Page1Size)
                             : 0U;
    Out.HasPage2 = HasPage2;
    Out.Page2Offset = 0U;
    Out.Page2SpanBytes = (HasPage2 && Page2Size <= std::numeric_limits<uint32_t>::max())
                             ? static_cast<uint32_t>(Page2Size)
                             : 0U;
    return Out;
  };
  if (Decoder == nullptr || HasTrailingPartialInsn || Page1Size == 0U ||
      Page1Size > std::numeric_limits<uint32_t>::max() ||
      Page1Size > std::numeric_limits<uint64_t>::max() - Page1BasePC) {
    return FailClosed();
  }
  const uint64_t Page1End = Page1BasePC + Page1Size;
  uint64_t Page2End = 0ULL;
  if (HasPage2) {
    if (Page2Size == 0U ||
        Page2Size > std::numeric_limits<uint32_t>::max() ||
        Page2Size > std::numeric_limits<uint64_t>::max() - Page2BasePC) {
      return FailClosed();
    }
    Page2End = Page2BasePC + Page2Size;
    // Reject overlapping Page1/Page2 ranges to avoid ambiguous block ownership.
    if (!(Page1End <= Page2BasePC || Page2End <= Page1BasePC)) {
      return FailClosed();
    }
  }
  const auto* Info = Decoder->GetDecodedBlockInfo();
  if (Info == nullptr || Info->Blocks.empty()) {
    return FailClosed();
  }

  using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
  uint64_t P1Min = std::numeric_limits<uint64_t>::max();
  uint64_t P1Max = 0ULL;
  uint64_t P2Min = std::numeric_limits<uint64_t>::max();
  uint64_t P2Max = 0ULL;
  bool SawP1 = false;
  bool SawP2 = false;
  for (const auto& Block : Info->Blocks) {
    if (Block.BlockStatus != Status::SUCCESS ||
        Block.Size == 0ULL ||
        Block.Size > std::numeric_limits<uint64_t>::max() - Block.Entry) {
      return FailClosed();
    }
    const uint64_t BlockEnd = Block.Entry + Block.Size;
    if (Block.Entry >= Page1BasePC && BlockEnd <= Page1End) {
      P1Min = std::min(P1Min, Block.Entry);
      P1Max = std::max(P1Max, BlockEnd);
      SawP1 = true;
    } else if (HasPage2 && Block.Entry >= Page2BasePC && BlockEnd <= Page2End) {
      P2Min = std::min(P2Min, Block.Entry);
      P2Max = std::max(P2Max, BlockEnd);
      SawP2 = true;
    } else if (HasPage2 && Page1End == Page2BasePC &&
               Block.Entry >= Page1BasePC && Block.Entry < Page1End &&
               BlockEnd > Page1End && BlockEnd <= Page2End) {
      // Sound contiguous P1 -> P2 straddling block: capture and fingerprint BOTH
      // exact tail of P1 [Block.Entry, Page1End) AND exact head of P2 [Page2BasePC, BlockEnd).
      // Zero assumptions about P2 from P1 alone; 3rd-page touches stay strictly rejected (Z3 W459).
      P1Min = std::min(P1Min, Block.Entry);
      P1Max = std::max(P1Max, Page1End);
      SawP1 = true;
      P2Min = std::min(P2Min, Page2BasePC);
      P2Max = std::max(P2Max, BlockEnd);
      SawP2 = true;
    } else {
      return FailClosed();
    }
  }
  if (!SawP1 || P1Min >= P1Max) {
    return FailClosed();
  }
  // Every page recorded in CodePages must be covered by Page1 (or Page2 when enabled).
  const uint64_t P1FirstPage = Page1BasePC & ~4095ULL;
  const uint64_t P1LastPage = (Page1End - 1ULL) & ~4095ULL;
  const uint64_t P2FirstPage = HasPage2 ? (Page2BasePC & ~4095ULL) : 0ULL;
  const uint64_t P2LastPage = HasPage2 ? ((Page2End - 1ULL) & ~4095ULL) : 0ULL;
  for (const uint64_t Pg : Info->CodePages) {
    const bool InP1 = (Pg >= P1FirstPage && Pg <= P1LastPage);
    const bool InP2 = HasPage2 && (Pg >= P2FirstPage && Pg <= P2LastPage);
    if (!InP1 && !InP2) {
      return FailClosed();
    }
  }

  ExactDecodedPageSpans Out {};
  Out.Sound = true;
  Out.Page1Offset = static_cast<uint32_t>(P1Min - Page1BasePC);
  Out.Page1SpanBytes = static_cast<uint32_t>(P1Max - P1Min);
  Out.HasPage2 = HasPage2 && SawP2;
  if (SawP2 && P2Min < P2Max) {
    Out.Page2Offset = static_cast<uint32_t>(P2Min - Page2BasePC);
    Out.Page2SpanBytes = static_cast<uint32_t>(P2Max - P2Min);
  }
  return Out;
}

bool CapturedIRListSnapshot::IsValid() const noexcept {
  if (CompactStorage) {
    if (DataOffset > CompactCapacity || DataSize > CompactCapacity - DataOffset ||
        ListOffset > CompactCapacity || ListSize > CompactCapacity - ListOffset) {
      return false;
    }
  } else if (SlabBase) {
    if (DataSize == 0U || ListSize == 0U) {
      return false;
    }
  }
  return ValidateBufferGeometry(
      reinterpret_cast<uintptr_t>(DataPtr()), DataSize,
      reinterpret_cast<uintptr_t>(ListPtr()), ListSize);
}

FEXCore::IR::IRListView CapturedIRListSnapshot::RestoreIRListView() const {
  return FEXCore::IR::IRListView(
      const_cast<void*>(static_cast<const void*>(DataPtr())),
      const_cast<void*>(static_cast<const void*>(ListPtr())),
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
#if defined(__STDCPP_DEFAULT_NEW_ALIGNMENT__) && __STDCPP_DEFAULT_NEW_ALIGNMENT__ >= 16
  uint8_t* Raw = static_cast<uint8_t*>(::operator new[](Needed, std::nothrow));
#else
  uint8_t* Raw = static_cast<uint8_t*>(
      ::operator new[](Needed, std::align_val_t{CapturedIRListSnapshot::kBufferAlignment}, std::nothrow));
#endif
  if (!Raw) {
    return false;
  }
  Buf.reset(Raw);
  Cap = Needed;
  return true;
}

constexpr size_t AlignUp16(size_t Val) noexcept {
  return (Val + 15U) & ~static_cast<size_t>(15U);
}
} // namespace

bool CapturedIRListSnapshot::CaptureIRListViewCompactInto(const FEXCore::IR::IRListView& IRView,
                                                          const ColdFrontendSnapshotMeta& Meta,
                                                          const uint8_t* InGuestBytesPtr,
                                                          size_t InGuestBytesLen,
                                                          CapturedIRListSnapshot& OutSnapshot) {
  return CaptureIRListViewCompactWithPage2Into(
      IRView, Meta, InGuestBytesPtr, InGuestBytesLen, nullptr, 0U, OutSnapshot);
}

bool CapturedIRListSnapshot::CaptureIRListViewCompactWithPage2Into(
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta,
    const uint8_t* Page1BytesPtr,
    size_t Page1BytesLen,
    const uint8_t* Page2BytesPtr,
    size_t Page2BytesLen,
    CapturedIRListSnapshot& OutSnapshot) {
  const uintptr_t SrcData = IRView.GetData();
  const size_t SrcDataSize = IRView.GetDataSize();
  const uintptr_t SrcList = IRView.GetListData();
  const size_t SrcListSize = IRView.GetListSize();

  if (!ValidateBufferGeometry(SrcData, SrcDataSize, SrcList, SrcListSize)) {
    return false;
  }
  if ((Page1BytesLen > 0U && Page1BytesPtr == nullptr) ||
      (Page2BytesLen > 0U && Page2BytesPtr == nullptr)) {
    return false;
  }
  const bool WasPostRA = IRView.PostRA();
  if (Meta.ProducerMaxInstructions != 0U &&
      (Meta.ProducerMaxInstructions != 32U || !WasPostRA ||
       !Meta.MultiblockClosed || Meta.HasTrailingPartialInsn ||
       Meta.DecodedInstructions == 0U || Meta.DecodedInstructions >= Meta.ProducerMaxInstructions)) {
    return false;
  }
  if (Page1BytesLen > kMaxDataBytes || Page2BytesLen > kMaxDataBytes) {
    return false;
  }
  const size_t TotalGuest = Page1BytesLen + Page2BytesLen;
  const size_t DataOff = AlignUp16(TotalGuest);
  const size_t ListOff = DataOff + AlignUp16(SrcDataSize);
  const size_t TotalNeeded = ListOff + SrcListSize;
  auto ChkCap__ = [&](const char* St, const void* OldCS, size_t OldCap, const void* NewCS, size_t NewCap) noexcept {
    const auto* H = IRView.GetHeader();
    if (!H || !H->PostRA) {
      std::fprintf(
          stderr,
          "wafex-cap-bisect: %s data=%p ds=%zu list=%p ls=%zu hdr=%p op=%u postra=%u blk=%u rip=0x%llx old_cs=%p old_cap=%zu new_cs=%p new_cap=%zu p1=%p+%zu p2=%p+%zu doff=%zu loff=%zu need=%zu\n",
          St, reinterpret_cast<const void*>(IRView.GetData()), IRView.GetDataSize(),
          reinterpret_cast<const void*>(IRView.GetListData()), IRView.GetListSize(),
          static_cast<const void*>(H), H ? static_cast<unsigned>(H->Header.Op) : 0U,
          H ? static_cast<unsigned>(H->PostRA) : 0U, H ? H->BlockCount : 0U,
          static_cast<unsigned long long>(H ? H->OriginalRIP : 0ULL),
          OldCS, OldCap, NewCS, NewCap,
          static_cast<const void*>(Page1BytesPtr), Page1BytesLen,
          static_cast<const void*>(Page2BytesPtr), Page2BytesLen,
          DataOff, ListOff, TotalNeeded);
      std::fflush(stderr);
    }
  };
  const void* OldCS__ = OutSnapshot.CompactStorage.get();
  const size_t OldCap__ = OutSnapshot.CompactCapacity;
  ChkCap__("s0_entry", OldCS__, OldCap__, nullptr, 0U);
  if (TotalNeeded < ListOff) {
    return false;
  }
  if (!(OutSnapshot.CompactStorage && OutSnapshot.CompactCapacity >= TotalNeeded)) {
#if defined(__STDCPP_DEFAULT_NEW_ALIGNMENT__) && __STDCPP_DEFAULT_NEW_ALIGNMENT__ >= 16
    uint8_t* Raw__ = static_cast<uint8_t*>(::operator new[](TotalNeeded, std::nothrow));
#else
    uint8_t* Raw__ = static_cast<uint8_t*>(
        ::operator new[](TotalNeeded, std::align_val_t{CapturedIRListSnapshot::kBufferAlignment}, std::nothrow));
#endif
    ChkCap__("s1_after_new", OldCS__, OldCap__, Raw__, TotalNeeded);
    if (!Raw__) {
      return false;
    }
    OutSnapshot.CompactStorage.reset(Raw__);
    OutSnapshot.CompactCapacity = TotalNeeded;
    ChkCap__("s2_after_reset", OldCS__, OldCap__, Raw__, TotalNeeded);
  }
  uint8_t* Base = OutSnapshot.CompactStorage.get();
  if (Page1BytesLen > 0U) {
    std::memcpy(Base, Page1BytesPtr, Page1BytesLen);
  }
  if (Page2BytesLen > 0U) {
    std::memcpy(Base + Page1BytesLen, Page2BytesPtr, Page2BytesLen);
  }
  ChkCap__("s3_after_guest_cp", OldCS__, OldCap__, Base, OutSnapshot.CompactCapacity);
  std::memcpy(Base + DataOff, reinterpret_cast<const void*>(SrcData), SrcDataSize);
  ChkCap__("s4_after_data_cp", OldCS__, OldCap__, Base, OutSnapshot.CompactCapacity);
  std::memcpy(Base + ListOff, reinterpret_cast<const void*>(SrcList), SrcListSize);
  ChkCap__("s5_after_list_cp", OldCS__, OldCap__, Base, OutSnapshot.CompactCapacity);
  OutSnapshot.Data.reset();
  OutSnapshot.DataCapacity = 0;
  OutSnapshot.ListData.reset();
  OutSnapshot.ListCapacity = 0;
  ChkCap__("s6_after_dl_reset", OldCS__, OldCap__, Base, OutSnapshot.CompactCapacity);
  OutSnapshot.GuestBytesSize = Page1BytesLen;
  OutSnapshot.Page2BytesSize = Page2BytesLen;
  OutSnapshot.CompactUsedBytes = TotalNeeded;
  OutSnapshot.DataOffset = DataOff;
  OutSnapshot.ListOffset = ListOff;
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
  OutSnapshot.CallSiteInsns = Meta.CallSiteInsns;
  OutSnapshot.CallSiteBytes = Meta.CallSiteBytes;
  OutSnapshot.CallSiteTarget = Meta.CallSiteTarget;
  OutSnapshot.SnapshotMarkerFlags = Meta.SnapshotMarkerFlags;
  return true;
}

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
  OutSnapshot.CallSiteInsns = Meta.CallSiteInsns;
  OutSnapshot.CallSiteBytes = Meta.CallSiteBytes;
  OutSnapshot.CallSiteTarget = Meta.CallSiteTarget;
  OutSnapshot.SnapshotMarkerFlags = Meta.SnapshotMarkerFlags;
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
  std::memcpy(OutPayload.data() + sizeof(Hdr), DataPtr(), DataSize);
  std::memcpy(OutPayload.data() + sizeof(Hdr) + DataSize, ListPtr(), ListSize);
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

namespace {
bool IsValidTerminalExitNode(const FEXCore::IR::IRListView& IRView,
                             FEXCore::IR::OrderedNode* Node) noexcept {
  const auto* Exit = IRView.GetOp<FEXCore::IR::IROp_ExitFunction>(Node);
  if (!Exit || Exit->NewRIP.IsInvalid() || !Exit->CallReturnBlock.IsInvalid()) {
    return false;
  }
  if (Exit->Hint == FEXCore::IR::BranchHint::Return) {
    return true;
  }
  // Strictly reject ALL BranchHint::Call exits (direct AND indirect):
  // Z3 W420 proved FEX multiblock=true decodes the return-site fallthrough
  // continuation block after indirect CALL (m_dblk=2, ir_eq=0/0, wasm_eq=0).
  if (Exit->Hint != FEXCore::IR::BranchHint::None) {
    return false;
  }
  FEXCore::IR::OrderedNodeWrapper Ref = Exit->NewRIP;
  for (int Hop = 0; Hop < 8; ++Hop) {
    if (Ref.IsInvalid()) {
      return false;
    }
    if (Ref.IsImmediate()) {
      return IRView.PostRA();
    }
    const auto* Target = IRView.GetOp<FEXCore::IR::IROp_Header>(Ref);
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
      return true;
    default:
      return false;
    }
  }
  return false;
}
} // namespace

CapturedIRListSnapshot::ClosedBlockClassification
CapturedIRListSnapshot::ClassifyClosedBlockForReuse(const FEXCore::IR::IRListView& IRView,
                                                    uint64_t BasePC,
                                                    size_t CodeSize,
                                                    bool HasPage2) noexcept {
  (void)BasePC;
  const bool TermOk = IsTerminalExitForBudgetProof(IRView);
  const bool ClosedOk = TermOk && !HasPage2 && CodeSize > 0U;
  return ClosedBlockClassification{ClosedOk, TermOk};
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
  const auto* Hdr = IRView.GetHeader();
  if (Hdr == nullptr || Hdr->BlockCount != 1U) {
    return false; // O(1) multi-block rejection without scanning ops.
  }
  for (auto [BlockNode, BlockHeader] : IRView.GetBlocks()) {
    (void)BlockHeader;
    // O(1) tail-first check: reject any block whose last op is not a valid
    // Return or indirect dynamic jump exit before scanning the block body.
    const auto* Block = IRView.GetOp<FEXCore::IR::IROp_CodeBlock>(BlockNode);
    if (!Block || Block->Last.IsInvalid()) {
      return false;
    }
    auto CodeLast = IRView.at(Block->Last);
    --CodeLast;
    auto [TailNode, TailOp] = CodeLast();
    if (!TailOp || TailOp->Op != FEXCore::IR::IROps::OP_EXITFUNCTION ||
        !IsValidTerminalExitNode(IRView, TailNode)) {
      return false;
    }
    size_t ExitCount = 0;
    for (auto [Node, Op] : IRView.GetCode(BlockNode)) {
      if (!Op || Op->Op == FEXCore::IR::IROps::OP_DUMMY ||
          Op->Op == FEXCore::IR::IROps::OP_CONDJUMP ||
          Op->Op == FEXCore::IR::IROps::OP_JUMP ||
          Op->Op == FEXCore::IR::IROps::OP_SYSCALL ||
          Op->Op == FEXCore::IR::IROps::OP_WASMSYSCALL) {
        return false;
      }
      if (Op->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
        ++ExitCount;
        if (ExitCount > 1U || Node != TailNode) {
          return false;
        }
      }
    }
    return ExitCount == 1U;
  }
  return false;
}

namespace {
uint64_t MixContentU64(uint64_t H, uint64_t V) noexcept {
  H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
  return H;
}

uint64_t ComputeContentKeyHash(const ColdFrontendReuseKey& K,
                               uint64_t BytesHash,
                               uint32_t P1SpanLen) noexcept {
  uint64_t H = 0xcbf29ce484222325ULL;
  H = MixContentU64(H, BytesHash);
  H = MixContentU64(H, P1SpanLen);
  H = MixContentU64(H, static_cast<uint64_t>(K.GuestArch));
  H = MixContentU64(H, static_cast<uint64_t>(K.AddressMode));
  H = MixContentU64(H, static_cast<uint64_t>(K.DispatchMode));
  H = MixContentU64(H, static_cast<uint64_t>(K.RegionKind));
  const uint32_t EffBudget =
      (K.SnapshotLimitDowngradedFrom != 0U) ? K.SnapshotLimitDowngradedFrom : K.MaxInstructions;
  H = MixContentU64(H, static_cast<uint64_t>(EffBudget));
  const uint64_t Flags =
      (K.Compat32 ? (1ULL << 0) : 0ULL) |
      (K.EnableMultiblock ? (1ULL << 1) : 0ULL) |
      (K.EnableTailChaining ? (1ULL << 2) : 0ULL) |
      (K.HoistFastMemHelpers ? (1ULL << 3) : 0ULL) |
      (K.ElideStraightlineBudgetCheck ? (1ULL << 4) : 0ULL) |
      (K.InlineExternalTLB ? (1ULL << 5) : 0ULL) |
      (K.ReadOnlyMemory ? (1ULL << 6) : 0ULL) |
      (K.TrapFlagOrSingleStep ? (1ULL << 7) : 0ULL) |
      (K.HasPage2 ? (1ULL << 8) : 0ULL);
  H = MixContentU64(H, Flags);
  return H;
}

uint64_t ComputeContentKeyHashView(const ColdFrontendReuseKeyView& K,
                                   uint64_t BytesHash,
                                   uint32_t P1SpanLen) noexcept {
  uint64_t H = 0xcbf29ce484222325ULL;
  H = MixContentU64(H, BytesHash);
  H = MixContentU64(H, P1SpanLen);
  H = MixContentU64(H, static_cast<uint64_t>(K.GuestArch));
  H = MixContentU64(H, static_cast<uint64_t>(K.AddressMode));
  H = MixContentU64(H, static_cast<uint64_t>(K.DispatchMode));
  H = MixContentU64(H, static_cast<uint64_t>(K.RegionKind));
  const uint32_t EffBudget =
      (K.SnapshotLimitDowngradedFrom != 0U) ? K.SnapshotLimitDowngradedFrom : K.MaxInstructions;
  H = MixContentU64(H, static_cast<uint64_t>(EffBudget));
  const uint64_t Flags =
      (K.Compat32 ? (1ULL << 0) : 0ULL) |
      (K.EnableMultiblock ? (1ULL << 1) : 0ULL) |
      (K.EnableTailChaining ? (1ULL << 2) : 0ULL) |
      (K.HoistFastMemHelpers ? (1ULL << 3) : 0ULL) |
      (K.ElideStraightlineBudgetCheck ? (1ULL << 4) : 0ULL) |
      (K.InlineExternalTLB ? (1ULL << 5) : 0ULL) |
      (K.ReadOnlyMemory ? (1ULL << 6) : 0ULL) |
      (K.TrapFlagOrSingleStep ? (1ULL << 7) : 0ULL) |
      (K.HasPage2 ? (1ULL << 8) : 0ULL);
  H = MixContentU64(H, Flags);
  return H;
}

uint32_t PackPrefix4(const uint8_t* Ptr, size_t Avail) noexcept {
  uint32_t P = 0U;
  if (Avail >= 4U) {
    std::memcpy(&P, Ptr, 4U);
  } else {
    for (size_t I = 0U; I < Avail; ++I) {
      P |= static_cast<uint32_t>(Ptr[I]) << (I * 8U);
    }
  }
  return P;
}

uint8_t ComputePrefixTier(size_t Avail) noexcept {
  if (Avail >= 16U) { return 3U; }
  if (Avail >= 8U)  { return 2U; }
  if (Avail >= 4U)  { return 1U; }
  return 0U;
}

size_t TierPrefixLen(uint8_t Tier) noexcept {
  if (Tier == 3U) { return 16U; }
  if (Tier == 2U) { return 8U; }
  if (Tier == 1U) { return 4U; }
  return 1U;
}

uint64_t HashPrefixBytes64(const uint8_t* Ptr, size_t Len) noexcept {
  return ColdProbeFallbackReuseSession::FastPrefixHash64(Ptr, Len);
}

// Fast packed mode-hash replacing 10 serial MixContentU64 calls (in-RAM index ONLY — Z3 W489).
template <typename KeyT>
uint64_t ComputeTierPrefixModeHashPacked(uint8_t Tier,
                                         uint64_t PrefixBytesHash,
                                         const KeyT& K) noexcept {
  const uint32_t EffBudget =
      (K.SnapshotLimitDowngradedFrom != 0U) ? K.SnapshotLimitDowngradedFrom : K.MaxInstructions;
  const uint64_t Flags =
      (K.Compat32 ? (1ULL << 0) : 0ULL) |
      (K.EnableMultiblock ? (1ULL << 1) : 0ULL) |
      (K.EnableTailChaining ? (1ULL << 2) : 0ULL) |
      (K.HoistFastMemHelpers ? (1ULL << 3) : 0ULL) |
      (K.ElideStraightlineBudgetCheck ? (1ULL << 4) : 0ULL) |
      (K.InlineExternalTLB ? (1ULL << 5) : 0ULL) |
      (K.ReadOnlyMemory ? (1ULL << 6) : 0ULL) |
      (K.TrapFlagOrSingleStep ? (1ULL << 7) : 0ULL) |
      (K.HasPage2 ? (1ULL << 8) : 0ULL);
  const uint64_t MetaPacked =
      static_cast<uint64_t>(Tier) |
      (static_cast<uint64_t>(K.GuestArch) << 8) |
      (static_cast<uint64_t>(K.AddressMode) << 16) |
      (static_cast<uint64_t>(K.DispatchMode) << 24) |
      (static_cast<uint64_t>(static_cast<uint8_t>(K.RegionKind)) << 32) |
      (Flags << 40);
  uint64_t H = PrefixBytesHash ^ (MetaPacked * 0xbf58476d1ce4e5b9ULL);
  H ^= (static_cast<uint64_t>(EffBudget) * 0x9e3779b97f4a7c55ULL);
  // Z3 W474: HasPage2 entries strictly require identical EntryPC & 4095ULL.
  if (K.HasPage2) {
    H ^= (K.EntryPC & 4095ULL) * 0x94d049bb133111ebULL;
  }
  H ^= H >> 31;
  H *= 0xd6e8feb86659fd93ULL;
  H ^= H >> 29;
  return H;
}

uint64_t ComputeTierPrefixModeHash(uint8_t Tier,
                                   uint64_t PrefixBytesHash,
                                   const ColdFrontendReuseKey& K) noexcept {
  return ComputeTierPrefixModeHashPacked(Tier, PrefixBytesHash, K);
}

uint64_t ComputeTierPrefixModeHashView(uint8_t Tier,
                                       uint64_t PrefixBytesHash,
                                       const ColdFrontendReuseKeyView& K) noexcept {
  return ComputeTierPrefixModeHashPacked(Tier, PrefixBytesHash, K);
}

inline uint32_t RawTierBloomBitFromHash(uint64_t BytesHash) noexcept {
  return static_cast<uint32_t>((BytesHash >> 52) & 4095U);
}

inline uint32_t Page2Prefix4Bit(uint32_t P4) noexcept {
  return static_cast<uint32_t>((static_cast<uint64_t>(P4) * 0x9E3779B97F4A7C15ULL) >> 52) & 4095U;
}

// Strict overflow-safe proof that an inlined callee [CallSiteTarget, CallSiteTarget+CallSiteBytes)
// is 100% contained within the verified P1 or P2 byte span (Z3 W468).
bool IsCallSiteFullyInVerifiedSpan(const ColdFrontendReuseKey& K,
                                   const CapturedIRListSnapshot& S,
                                   uint32_t P1Off,
                                   uint32_t P2Off) noexcept {
  if (S.CallSiteBytes == 0U || S.CallSiteTarget == 0ULL ||
      S.CallSiteBytes > std::numeric_limits<uint64_t>::max() - S.CallSiteTarget) {
    return false;
  }
  const uint64_t Tgt = S.CallSiteTarget;
  const uint64_t End = Tgt + static_cast<uint64_t>(S.CallSiteBytes);
  if (S.GuestBytesSize > 0U &&
      P1Off <= std::numeric_limits<uint64_t>::max() - K.BasePC &&
      S.GuestBytesSize <= std::numeric_limits<uint64_t>::max() - (K.BasePC + P1Off)) {
    const uint64_t P1Start = K.BasePC + P1Off;
    const uint64_t P1End = P1Start + S.GuestBytesSize;
    if (Tgt >= P1Start && End <= P1End) {
      return true;
    }
  }
  if (K.HasPage2 && S.Page2BytesSize > 0U &&
      P2Off <= std::numeric_limits<uint64_t>::max() - K.Page2Base &&
      S.Page2BytesSize <= std::numeric_limits<uint64_t>::max() - (K.Page2Base + P2Off)) {
    const uint64_t P2Start = K.Page2Base + P2Off;
    const uint64_t P2End = P2Start + S.Page2BytesSize;
    if (Tgt >= P2Start && End <= P2End) {
      return true;
    }
  }
  return false;
}

bool SameRebindModeAndBudget(const ColdFrontendReuseKey& Stored,
                             const ColdFrontendReuseKeyView& Query) noexcept {
  const bool BudgetOk =
      (Stored.MaxInstructions == Query.MaxInstructions &&
       Stored.SnapshotLimitDowngradedFrom == Query.SnapshotLimitDowngradedFrom) ||
      (Stored.SnapshotLimitDowngradedFrom != 0U &&
       !Stored.TrapFlagOrSingleStep &&
       Stored.MaxInstructions < Query.MaxInstructions &&
       Stored.SnapshotLimitDowngradedFrom == Query.MaxInstructions &&
       Query.SnapshotLimitDowngradedFrom == 0U);
  return Stored.GuestArch == Query.GuestArch &&
         Stored.AddressMode == Query.AddressMode &&
         Stored.DispatchMode == Query.DispatchMode &&
         Stored.RegionKind == Query.RegionKind &&
         BudgetOk &&
         Stored.BudgetContextSafe == Query.BudgetContextSafe &&
         Stored.BudgetMemoryPages == Query.BudgetMemoryPages &&
         Stored.Compat32 == Query.Compat32 &&
         Stored.EnableMultiblock == Query.EnableMultiblock &&
         Stored.EnableTailChaining == Query.EnableTailChaining &&
         Stored.HoistFastMemHelpers == Query.HoistFastMemHelpers &&
         Stored.ElideStraightlineBudgetCheck == Query.ElideStraightlineBudgetCheck &&
         Stored.InlineExternalTLB == Query.InlineExternalTLB &&
         Stored.ReadOnlyMemory == Query.ReadOnlyMemory &&
         Stored.TrapFlagOrSingleStep == Query.TrapFlagOrSingleStep &&
         Stored.CodePageEpoch == Query.CodePageEpoch &&
         Stored.PageAuthFlags == Query.PageAuthFlags &&
         Stored.SessionId == Query.SessionId;
}

FEXCore::IR::OrderedNodeWrapper ChaseCopies(
    const FEXCore::IR::IRListView& IRView,
    FEXCore::IR::OrderedNodeWrapper Ref) noexcept {
  for (int Hop = 0; Hop < 8; ++Hop) {
    if (Ref.IsInvalid() || Ref.IsImmediate()) {
      return Ref;
    }
    const auto* H = IRView.GetOp<FEXCore::IR::IROp_Header>(Ref);
    if (!H || H->Op != FEXCore::IR::IROps::OP_COPY) {
      return Ref;
    }
    Ref = IRView.GetOp<FEXCore::IR::IROp_Copy>(Ref)->Source;
  }
  return Ref;
}

bool IsEntrypointOffsetOp(FEXCore::IR::IROps Op) noexcept {
  return Op == FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET ||
         Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET;
}

bool IsConstantOp(FEXCore::IR::IROps Op) noexcept {
  return Op == FEXCore::IR::IROps::OP_CONSTANT ||
         Op == FEXCore::IR::IROps::OP_INLINECONSTANT;
}
} // namespace

FrontendPCRebindReport AnalyzeFrontendPCRebindability(
    const FEXCore::IR::IRListView& IRView,
    uint64_t ExpectedEntryPC,
    bool AllowRipRelativeData) noexcept {
  FrontendPCRebindPolicy Policy {};
  Policy.AllowRipRelativeData = AllowRipRelativeData;
  return AnalyzeFrontendPCRebindabilityWithPolicy(IRView, ExpectedEntryPC, Policy);
}

FrontendPCRebindReport AnalyzeFrontendPCRebindabilityWithPolicy(
    const FEXCore::IR::IRListView& IRView,
    uint64_t ExpectedEntryPC,
    const FrontendPCRebindPolicy& Policy) noexcept {
  FrontendPCRebindReport Rep {};
  const auto* Hdr = IRView.GetHeader();
  if (Hdr == nullptr || Hdr->BlockCount == 0U) {
    Rep.RejectReason = FrontendPCRebindRejectReason::NonPostRAOrNull;
    return Rep;
  }
  Rep.OriginalRIP = Hdr->OriginalRIP;
  if (ExpectedEntryPC != 0ULL && Hdr->OriginalRIP != 0ULL &&
      Hdr->OriginalRIP != ExpectedEntryPC) {
    Rep.RejectReason = FrontendPCRebindRejectReason::OriginalRIPMismatch;
    return Rep;
  }

  auto Reject = [&](FrontendPCRebindRejectReason R) noexcept {
    Rep.Rebindable = false;
    Rep.RejectReason = R;
    return Rep;
  };
  const bool IsPostRA = IRView.PostRA();
  bool SeenAnyEO = false;

  for (auto [BlockNode, BlockHeader] : IRView.GetBlocks()) {
    (void)BlockHeader;
    const auto* Block = IRView.GetOp<FEXCore::IR::IROp_CodeBlock>(BlockNode);
    if (!Block || Block->Begin.IsInvalid() || Block->Last.IsInvalid()) {
      return Reject(FrontendPCRebindRejectReason::InvalidIR);
    }
    uint32_t InlineEODefs = 0U;
    uint32_t InlineEOExitUses = 0U;
    // Track last StoreRegister value per context offset inside this block to
    // catch constant-folded `mov rax, imm; jmp rax` even across Store/Load,
    // AND track EntrypointOffset-proven physical regs for exact 64->64 CALL.
    struct RegConstEntry {
      uint32_t Offset;
      bool IsConst;
      bool IsEntryRel;
    };
    RegConstEntry RegConsts[32];
    size_t RegConstCount = 0U;
    uint32_t ConstCount = 0U;
    uint32_t EntryRelCount = 0U;
    bool HasAnyConst = false;
    bool HasAnyEntryRel = false;
    // Swap-with-last keeps RegConsts holding ONLY live IsConst/IsEntryRel entries
    // (0-2 typical instead of saturating 32 dead slots — Z3 W484).
    auto SetRegState = [&](uint32_t Off, bool IsConst, bool IsEntryRel) noexcept {
      if (!IsConst && !IsEntryRel) {
        if (RegConstCount == 0U) { return; }
        for (size_t I = 0U; I < RegConstCount; ++I) {
          if (RegConsts[I].Offset == Off) {
            if (RegConsts[I].IsConst) { HasAnyConst = (--ConstCount > 0U); }
            if (RegConsts[I].IsEntryRel) { HasAnyEntryRel = (--EntryRelCount > 0U); }
            RegConsts[I] = RegConsts[--RegConstCount];
            return;
          }
        }
        return;
      }
      for (size_t I = 0U; I < RegConstCount; ++I) {
        if (RegConsts[I].Offset == Off) {
          if (RegConsts[I].IsConst != IsConst) {
            ConstCount += IsConst ? 1U : static_cast<uint32_t>(-1);
            HasAnyConst = (ConstCount > 0U);
            RegConsts[I].IsConst = IsConst;
          }
          if (RegConsts[I].IsEntryRel != IsEntryRel) {
            EntryRelCount += IsEntryRel ? 1U : static_cast<uint32_t>(-1);
            HasAnyEntryRel = (EntryRelCount > 0U);
            RegConsts[I].IsEntryRel = IsEntryRel;
          }
          return;
        }
      }
      if (RegConstCount < 32U) {
        RegConsts[RegConstCount++] = RegConstEntry{Off, IsConst, IsEntryRel};
        if (IsConst) { ++ConstCount; HasAnyConst = true; }
        if (IsEntryRel) { ++EntryRelCount; HasAnyEntryRel = true; }
      }
    };
    auto SetRegConst = [&](uint32_t Off, bool IsConst) noexcept {
      SetRegState(Off, IsConst, false);
    };
    auto IsRegKnownConst = [&](uint32_t Off) noexcept {
      if (!HasAnyConst) { return false; }
      for (size_t I = 0U; I < RegConstCount; ++I) {
        if (RegConsts[I].Offset == Off) {
          return RegConsts[I].IsConst;
        }
      }
      return false;
    };
    auto IsRegKnownEntryRel = [&](uint32_t Off) noexcept {
      if (!HasAnyEntryRel) { return false; }
      for (size_t I = 0U; I < RegConstCount; ++I) {
        if (RegConsts[I].Offset == Off) {
          return RegConsts[I].IsEntryRel;
        }
      }
      return false;
    };

    auto PhysKey = [](FEXCore::IR::PhysicalRegister P) noexcept -> uint32_t {
      return (static_cast<uint32_t>(P.AsRegClass()) << 8) | static_cast<uint32_t>(P.Reg);
    };
    auto IsGprClass = [](FEXCore::IR::RegClass C) noexcept -> bool {
      return C == FEXCore::IR::RegClass::GPRFixed || C == FEXCore::IR::RegClass::GPR;
    };

    // Single-pass Copy-chased ref classification (eliminates 2-3x redundant ChaseCopies — Z3 W485).
    auto ClassifyRef = [&](FEXCore::IR::OrderedNodeWrapper Ref,
                           bool& OutConst, bool& OutEntryRel,
                           const FEXCore::IR::IROp_Header*& OutH) noexcept {
      OutConst = false; OutEntryRel = false; OutH = nullptr;
      if (Ref.IsInvalid()) { return; }
      if (Ref.IsImmediate()) {
        if (IsPostRA && RegConstCount > 0U) {
          const auto P = FEXCore::IR::PhysicalRegister(Ref);
          if (IsGprClass(P.AsRegClass())) {
            const uint32_t K = PhysKey(P);
            OutConst = IsRegKnownConst(K);
            OutEntryRel = IsRegKnownEntryRel(K);
          }
        }
        return;
      }
      const auto* H = IRView.GetOp<FEXCore::IR::IROp_Header>(Ref);
      OutH = H;
      if (!H) { return; }
      if (IsConstantOp(H->Op)) { OutConst = true; return; }
      if (IsEntrypointOffsetOp(H->Op)) { OutEntryRel = true; return; }
      if (H->Op == FEXCore::IR::IROps::OP_STOREREGISTER) {
        const auto* SR = IRView.GetOp<FEXCore::IR::IROp_StoreRegister>(Ref);
        if (SR) {
          const auto VRef = ChaseCopies(IRView, SR->Value);
          if (!VRef.IsInvalid() && !VRef.IsImmediate()) {
            const auto* VH = IRView.GetOp<FEXCore::IR::IROp_Header>(VRef);
            if (VH && IsConstantOp(VH->Op)) { OutConst = true; return; }
          } else if (VRef.IsImmediate() && IsPostRA && HasAnyConst) {
            const auto VP = FEXCore::IR::PhysicalRegister(VRef);
            if (IsGprClass(VP.AsRegClass()) && IsRegKnownConst(PhysKey(VP))) {
              OutConst = true; return;
            }
          }
        }
      }
      if (RegConstCount == 0U) { return; }
      if (H->Op == FEXCore::IR::IROps::OP_LOADREGISTER) {
        const auto* LR = IRView.GetOp<FEXCore::IR::IROp_LoadRegister>(Ref);
        if (LR) {
          const uint32_t K = (static_cast<uint32_t>(LR->Class) << 8) | LR->Reg;
          OutConst = IsRegKnownConst(K); OutEntryRel = IsRegKnownEntryRel(K);
          return;
        }
      } else if (H->Op == FEXCore::IR::IROps::OP_LOADCONTEXT) {
        const auto* LC = IRView.GetOp<FEXCore::IR::IROp_LoadContext>(Ref);
        if (LC) {
          const uint32_t K = 0x10000U + LC->Offset;
          OutConst = IsRegKnownConst(K); OutEntryRel = IsRegKnownEntryRel(K);
          return;
        }
      }
      if (IsPostRA) {
        const auto P = FEXCore::IR::PhysicalRegister(IRView.GetNode(Ref));
        if (IsGprClass(P.AsRegClass())) {
          const uint32_t K = PhysKey(P);
          OutConst = IsRegKnownConst(K); OutEntryRel = IsRegKnownEntryRel(K);
        }
      }
    };

    for (auto [Node, Op] : IRView.GetCode(BlockNode)) {
      if (!Op) {
        return Reject(FrontendPCRebindRejectReason::InvalidIR);
      }
      const auto O = Op->Op;
      switch (O) {
        case FEXCore::IR::IROps::OP_DUMMY:
          return Reject(FrontendPCRebindRejectReason::DummyOrUnsupportedOp);
        case FEXCore::IR::IROps::OP_PATCHABLEGUESTDATA:
        case FEXCore::IR::IROps::OP_PATCHABLEGUESTRIP:
        case FEXCore::IR::IROps::OP_PATCHABLEGUESTCRC:
          return Reject(FrontendPCRebindRejectReason::PatchableGuestOp);
        case FEXCore::IR::IROps::OP_BREAK:
          return Reject(FrontendPCRebindRejectReason::BreakOrFaultPC);
        case FEXCore::IR::IROps::OP_WASMSYSCALL:
        case FEXCore::IR::IROps::OP_SYSCALL:
          ++Rep.NumWasmSyscalls;
          if (!Policy.AllowSyscall) {
            return Reject(FrontendPCRebindRejectReason::SyscallOrThunk);
          }
          continue;
        case FEXCore::IR::IROps::OP_THUNK:
        case FEXCore::IR::IROps::OP_CALLBACKRETURN:
        case FEXCore::IR::IROps::OP_THREADREMOVECODEENTRY:
          return Reject(FrontendPCRebindRejectReason::SyscallOrThunk);
        case FEXCore::IR::IROps::OP_VALIDATECODE:
        case FEXCore::IR::IROps::OP_VALIDATECODEBYTES:
          return Reject(FrontendPCRebindRejectReason::ValidateCodeBytes);
        case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
          SeenAnyEO = true;
          ++Rep.NumEntrypointOffsets;
          if (!Policy.AllowRipRelativeData && !Policy.AllowExact64Call) {
            ++Rep.NumRipRelDataRefs;
          }
          if (IsPostRA) {
            const auto P = FEXCore::IR::PhysicalRegister(Node);
            if (IsGprClass(P.AsRegClass())) { SetRegState(PhysKey(P), false, true); }
          }
          continue;
        case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
          SeenAnyEO = true;
          ++Rep.NumInlineEntrypointOffsets;
          ++InlineEODefs;
          continue;
        case FEXCore::IR::IROps::OP_COPY:
          if (IsPostRA) {
            const auto* CP = IRView.GetOp<FEXCore::IR::IROp_Copy>(Node);
            const auto P = FEXCore::IR::PhysicalRegister(Node);
            if (CP && IsGprClass(P.AsRegClass())) {
              bool VC = false, VE = false; const FEXCore::IR::IROp_Header* VH = nullptr;
              ClassifyRef(ChaseCopies(IRView, CP->Source), VC, VE, VH);
              SetRegState(PhysKey(P), VC, VE);
            }
          }
          continue;
        case FEXCore::IR::IROps::OP_LOADREGISTER:
          if (IsPostRA && RegConstCount > 0U) {
            const auto* LR = IRView.GetOp<FEXCore::IR::IROp_LoadRegister>(Node);
            const auto P = FEXCore::IR::PhysicalRegister(Node);
            if (LR && IsGprClass(P.AsRegClass())) {
              const uint32_t Key = (static_cast<uint32_t>(LR->Class) << 8) | LR->Reg;
              SetRegState(PhysKey(P), IsRegKnownConst(Key), IsRegKnownEntryRel(Key));
            }
          }
          continue;
        case FEXCore::IR::IROps::OP_LOADCONTEXT:
          if (IsPostRA && RegConstCount > 0U) {
            const auto* LC = IRView.GetOp<FEXCore::IR::IROp_LoadContext>(Node);
            const auto P = FEXCore::IR::PhysicalRegister(Node);
            if (LC && IsGprClass(P.AsRegClass())) {
              const uint32_t Key = 0x10000U + LC->Offset;
              SetRegState(PhysKey(P), IsRegKnownConst(Key), IsRegKnownEntryRel(Key));
            }
          }
          continue;
        case FEXCore::IR::IROps::OP_STOREREGISTER: {
          const auto* SR = IRView.GetOp<FEXCore::IR::IROp_StoreRegister>(Node);
          if (SR) {
            bool VC = false, VE = false; const FEXCore::IR::IROp_Header* VH = nullptr;
            ClassifyRef(ChaseCopies(IRView, SR->Value), VC, VE, VH);
            if (VH && IsEntrypointOffsetOp(VH->Op)) {
              ++Rep.NumRipRelDataRefs;
            }
            if (IsPostRA) {
              const auto Dest = FEXCore::IR::PhysicalRegister(Node);
              if (IsGprClass(Dest.AsRegClass())) {
                SetRegState(PhysKey(Dest), VC, VE);
              }
            }
          }
          continue;
        }
        case FEXCore::IR::IROps::OP_STORECONTEXT: {
          const auto* SC = IRView.GetOp<FEXCore::IR::IROp_StoreContext>(Node);
          if (SC) {
            bool VC = false, VE = false; const FEXCore::IR::IROp_Header* VH = nullptr;
            ClassifyRef(ChaseCopies(IRView, SC->Value), VC, VE, VH);
            if (VH && IsEntrypointOffsetOp(VH->Op)) {
              ++Rep.NumRipRelDataRefs;
            }
            SetRegState(0x10000U + SC->Offset, VC, VE);
          }
          continue;
        }
        case FEXCore::IR::IROps::OP_EXITFUNCTION: {
          const auto* Exit = IRView.GetOp<FEXCore::IR::IROp_ExitFunction>(Node);
          if (!Exit || Exit->NewRIP.IsInvalid()) {
            return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
          }
          if (Exit->PatchSiteAddress != 0 || Exit->PatchSiteSize != 0) {
            return Reject(FrontendPCRebindRejectReason::PatchSiteNonZero);
          }
          const auto TargetRef = ChaseCopies(IRView, Exit->NewRIP);
          if (Exit->Hint == FEXCore::IR::BranchHint::Call ||
              !Exit->CallReturnAddress.IsInvalid() ||
              !Exit->CallReturnBlock.IsInvalid()) {
            ++Rep.NumCallExits;
            if (!Policy.AllowExact64Call ||
                Exit->Hint != FEXCore::IR::BranchHint::Call) {
              return Reject(FrontendPCRebindRejectReason::CallExitDisallowed);
            }
            bool TgtConst = false, TgtEntryRel = false; const FEXCore::IR::IROp_Header* TgtH = nullptr;
            ClassifyRef(TargetRef, TgtConst, TgtEntryRel, TgtH);
            const auto RetR = ChaseCopies(IRView, Exit->CallReturnAddress);
            bool RetConst = false, RetEntryRel = false; const FEXCore::IR::IROp_Header* RetH = nullptr;
            if (!RetR.IsInvalid()) { ClassifyRef(RetR, RetConst, RetEntryRel, RetH); }
            const bool TgtOk = TgtEntryRel || !TgtConst;
            const bool RetBlockOk = Exit->CallReturnBlock.IsInvalid() || !RetR.IsInvalid();
            const bool RetOk = RetR.IsInvalid() || RetEntryRel;
            if (!TgtOk || !RetBlockOk || !RetOk) {
              return Reject(FrontendPCRebindRejectReason::CallExitDisallowed);
            }
            if (TgtH && TgtH->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
              ++InlineEOExitUses;
            }
            if (RetH && RetH->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
              ++InlineEOExitUses;
            }
            if (TgtEntryRel) {
              ++Rep.NumDirectExitTargets;
            } else {
              ++Rep.NumIndirectExits;
            }
            continue;
          }
          if (TargetRef.IsInvalid()) {
            return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
          }
          bool TgtConst = false, TgtEntryRel = false; const FEXCore::IR::IROp_Header* TH = nullptr;
          if (!TargetRef.IsImmediate()) {
            TH = IRView.GetOp<FEXCore::IR::IROp_Header>(TargetRef);
            if (!TH) {
              return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
            }
            if (IsEntrypointOffsetOp(TH->Op)) {
              if (TH->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
                ++InlineEOExitUses;
              }
              ++Rep.NumDirectExitTargets;
              continue;
            }
          }
          if (Exit->Hint == FEXCore::IR::BranchHint::Return) {
            if (!TargetRef.IsImmediate() && (!TH || IsConstantOp(TH->Op))) {
              return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
            }
            ++Rep.NumReturnExits;
            continue;
          }
          ClassifyRef(TargetRef, TgtConst, TgtEntryRel, TH);
          if (TgtConst) {
            return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
          }
          if (Exit->Hint == FEXCore::IR::BranchHint::None) {
            ++Rep.NumIndirectExits;
          } else {
            return Reject(FrontendPCRebindRejectReason::ExitTargetUnproven);
          }
          continue;
        }
        default:
          break;
      }
      if (IsConstantOp(O)) {
        ++Rep.NumConstantsKeptVerbatim;
        if (IsPostRA) {
          const auto P = FEXCore::IR::PhysicalRegister(Node);
          if (IsGprClass(P.AsRegClass())) { SetRegConst(PhysKey(P), true); }
        }
        continue;
      }
      // Fast-skip per-arg EO chase whenever no EntrypointOffset has been defined yet (Z3 W485).
      if (SeenAnyEO) {
        const uint8_t NumArgs = FEXCore::IR::GetRAArgs(O);
        for (uint8_t A = 0U; A < NumArgs; ++A) {
          const auto ArgW = Op->Args[A];
          if (ArgW.IsInvalid() || ArgW.IsImmediate()) { continue; }
          const auto ArgRef = ChaseCopies(IRView, ArgW);
          if (!ArgRef.IsInvalid() && !ArgRef.IsImmediate()) {
            const auto* AH = IRView.GetOp<FEXCore::IR::IROp_Header>(ArgRef);
            if (AH && IsEntrypointOffsetOp(AH->Op)) {
              ++Rep.NumRipRelDataRefs;
            }
          }
        }
      }
      if (IsPostRA && RegConstCount > 0U) {
        const auto P = FEXCore::IR::PhysicalRegister(Node);
        if (IsGprClass(P.AsRegClass())) {
          SetRegConst(PhysKey(P), false);
        }
      }
    }
    if (InlineEODefs > InlineEOExitUses) {
      Rep.NumRipRelDataRefs += (InlineEODefs - InlineEOExitUses);
    }
  }

  if (!Policy.AllowRipRelativeData && Rep.NumRipRelDataRefs > 0U) {
    return Reject(FrontendPCRebindRejectReason::RipRelativeDataRef);
  }
  if (!Policy.AllowRipRelativeData && Policy.AllowExact64Call &&
      Rep.NumCallExits == 0U && Rep.NumEntrypointOffsets > 0U) {
    return Reject(FrontendPCRebindRejectReason::RipRelativeDataRef);
  }
  Rep.Rebindable = true;
  Rep.RejectReason = FrontendPCRebindRejectReason::None;
  return Rep;
}

bool TryRebindFrontendIRToPC(const CapturedIRListSnapshot& Source,
                             uint64_t SourceEntryPC,
                             uint64_t TargetEntryPC,
                             CapturedIRListSnapshot& OutRebound,
                             FrontendPCRebindReport* OutReport,
                             bool AllowRipRelativeData) {
  FrontendPCRebindPolicy Policy {};
  Policy.AllowRipRelativeData = AllowRipRelativeData;
  return TryRebindFrontendIRToPCWithPolicy(
      Source, SourceEntryPC, TargetEntryPC, Policy, OutRebound, OutReport);
}

bool TryRebindFrontendIRToPCWithPolicy(const CapturedIRListSnapshot& Source,
                                       uint64_t SourceEntryPC,
                                       uint64_t TargetEntryPC,
                                       const FrontendPCRebindPolicy& Policy,
                                       CapturedIRListSnapshot& OutRebound,
                                       FrontendPCRebindReport* OutReport) {
  CapturedIRListSnapshot Tmp;
  if (!TryRebindFrontendIRToPCInto(Source, SourceEntryPC, TargetEntryPC, Policy, Tmp, OutReport)) {
    return false;
  }
  OutRebound = std::move(Tmp);
  return true;
}

bool TryRebindFrontendIRToPCInto(const CapturedIRListSnapshot& Source,
                                 uint64_t SourceEntryPC,
                                 uint64_t TargetEntryPC,
                                 const FrontendPCRebindPolicy& Policy,
                                 CapturedIRListSnapshot& OutRebound,
                                 FrontendPCRebindReport* OutReport,
                                 RebindSplitAudit* OutAudit) {
  if (OutReport) {
    *OutReport = {};
  }
  if (OutAudit) {
    *OutAudit = {};
  }
  const auto AuditNow = [](bool On) noexcept {
    return On ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
  };
  const auto AuditMs = [](std::chrono::steady_clock::time_point A,
                          std::chrono::steady_clock::time_point B) noexcept -> double {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(B - A).count() / 1e6;
  };
  const auto TReloc0 = AuditNow(OutAudit != nullptr);
  if (&Source == &OutRebound || !Source.IsValid() || Source.HasTrailingPartialInsn) {
    if (OutReport) {
      OutReport->RejectReason = FrontendPCRebindRejectReason::InvalidIR;
    }
    return false;
  }
  // Defense-in-depth leaf-inline guard (Z2 W516 / Z3 W468): CallSiteInsns != 0
  // marks a caller whose direct call rel32 triggered leaf-inlining. Fail closed
  // unless caller explicitly opts into AllowInSpanInlinedCall (under full PIE
  // + AllowExact64Call) with valid CallSiteTarget/CallSiteBytes; callers with
  // span metadata (TryMatchSlot/TryCandidate) also enforce full P1/P2 containment.
  const bool AllowInlinedCall =
      (Source.CallSiteInsns != 0U) &&
      Policy.AllowInSpanInlinedCall && Policy.AllowExact64Call &&
      Policy.AllowRipRelativeData &&
      Source.CallSiteBytes > 0U && Source.CallSiteTarget != 0ULL;
  if (Source.CallSiteInsns != 0U && !AllowInlinedCall) {
    if (OutReport) {
      OutReport->RejectReason = FrontendPCRebindRejectReason::CallExitDisallowed;
    }
    return false;
  }
  const uint8_t RequiredBit =
      Policy.AllowSyscall
          ? ((Policy.AllowRipRelativeData && Policy.AllowExact64Call)
                 ? CapturedIRListSnapshot::kRebindMaskPieExact64Syscall
                 : 0U)
          : (!Policy.AllowRipRelativeData && !Policy.AllowExact64Call)
                ? CapturedIRListSnapshot::kRebindMaskStrict
                : (Policy.AllowRipRelativeData && !Policy.AllowExact64Call)
                      ? CapturedIRListSnapshot::kRebindMaskPieRipRel
                      : (Policy.AllowRipRelativeData && Policy.AllowExact64Call)
                            ? CapturedIRListSnapshot::kRebindMaskPieExact64
                            : 0U;
  const bool PreVerified =
      !AllowInlinedCall &&
      (RequiredBit != 0U) &&
      (OutReport == nullptr) &&
      (Source.ProvenRebindSourcePC == SourceEntryPC) &&
      ((Source.ProvenRebindPolicyMask & RequiredBit) != 0U);
  if (!PreVerified) {
    const auto SrcView = Source.RestoreIRListView();
    FrontendPCRebindReport Rep =
        AnalyzeFrontendPCRebindabilityWithPolicy(SrcView, SourceEntryPC, Policy);
    if (OutReport) {
      *OutReport = Rep;
    }
    if (!Rep.Rebindable) {
      return false;
    }
  }
  uint64_t NewBoundaryPC = 0ULL;
  if (Source.ExactExceptionBoundaryPC != 0ULL) {
    if (Source.ExactExceptionBoundaryPC < SourceEntryPC) {
      if (OutReport) {
        OutReport->Rebindable = false;
        OutReport->RejectReason = FrontendPCRebindRejectReason::OffsetOverflow;
      }
      return false;
    }
    const uint64_t RelBoundary = Source.ExactExceptionBoundaryPC - SourceEntryPC;
    if (RelBoundary > std::numeric_limits<uint64_t>::max() - TargetEntryPC) {
      if (OutReport) {
        OutReport->Rebindable = false;
        OutReport->RejectReason = FrontendPCRebindRejectReason::OffsetOverflow;
      }
      return false;
    }
    NewBoundaryPC = TargetEntryPC + RelBoundary;
  }
  uint64_t NewCallTarget = 0ULL;
  if (Policy.AllowExact64Call && Source.CallSiteTarget != 0ULL) {
    if (Source.CallSiteTarget >= SourceEntryPC) {
      const uint64_t Rel = Source.CallSiteTarget - SourceEntryPC;
      if (Rel > std::numeric_limits<uint64_t>::max() - TargetEntryPC) {
        if (OutReport) {
          OutReport->Rebindable = false;
          OutReport->RejectReason = FrontendPCRebindRejectReason::OffsetOverflow;
        }
        return false;
      }
      NewCallTarget = TargetEntryPC + Rel;
    } else {
      const uint64_t Rel = SourceEntryPC - Source.CallSiteTarget;
      if (Rel > TargetEntryPC) {
        if (OutReport) {
          OutReport->Rebindable = false;
          OutReport->RejectReason = FrontendPCRebindRejectReason::OffsetOverflow;
        }
        return false;
      }
      NewCallTarget = TargetEntryPC - Rel;
    }
  }

  // Reuse existing aligned scratch buffers when capacity suffices (0 allocs
  // on steady-state calls; Source stays strictly immutable).
  const auto TCopy0 = AuditNow(OutAudit != nullptr);
  if (OutAudit) {
    OutAudit->RelocMs += AuditMs(TReloc0, TCopy0);
  }
  if (!EnsureAlignedCapacity(OutRebound.Data, OutRebound.DataCapacity, Source.DataSize) ||
      !EnsureAlignedCapacity(OutRebound.ListData, OutRebound.ListCapacity, Source.ListSize)) {
    return false;
  }
  if (OutRebound.CompactStorage) {
    OutRebound.CompactStorage.reset();
  }
  OutRebound.SlabBase = nullptr;
  OutRebound.CompactCapacity = 0U;
  OutRebound.CompactUsedBytes = 0U;
  OutRebound.GuestBytesSize = 0U;
  OutRebound.Page2BytesSize = 0U;
  OutRebound.DataOffset = 0U;
  OutRebound.ListOffset = 0U;
  std::memcpy(OutRebound.Data.get(), Source.DataPtr(), Source.DataSize);
  std::memcpy(OutRebound.ListData.get(), Source.ListPtr(), Source.ListSize);
  const auto TFin0 = AuditNow(OutAudit != nullptr);
  if (OutAudit) {
    OutAudit->CopyMs += AuditMs(TCopy0, TFin0);
  }
  OutRebound.DataSize = Source.DataSize;
  OutRebound.ListSize = Source.ListSize;
  OutRebound.WasPostRA = Source.WasPostRA;
  OutRebound.DecodedInstructions = Source.DecodedInstructions;
  OutRebound.DecodedBytes = Source.DecodedBytes;
  OutRebound.ExactExceptionBoundaryPC = NewBoundaryPC;
  OutRebound.PageAuthFlags = Source.PageAuthFlags;
  OutRebound.HasTrailingPartialInsn = Source.HasTrailingPartialInsn;
  OutRebound.CodePageEpoch = Source.CodePageEpoch;
  OutRebound.SessionId = Source.SessionId;
  OutRebound.VerifiedSnapshotReads = Source.VerifiedSnapshotReads;
  OutRebound.VerifiedMarkerCount = Source.VerifiedMarkerCount;
  OutRebound.MultiblockClosed = Source.MultiblockClosed;
  OutRebound.ProducerMaxInstructions = Source.ProducerMaxInstructions;
  OutRebound.CallSiteInsns = Policy.AllowExact64Call ? Source.CallSiteInsns : 0U;
  OutRebound.CallSiteBytes = Policy.AllowExact64Call ? Source.CallSiteBytes : 0U;
  OutRebound.CallSiteTarget = NewCallTarget;
  OutRebound.SnapshotMarkerFlags = Source.SnapshotMarkerFlags;
  OutRebound.ProvenRebindPolicyMask = Source.ProvenRebindPolicyMask;
  OutRebound.ProvenRebindSourcePC =
      (Source.ProvenRebindPolicyMask != 0U) ? TargetEntryPC : 0ULL;

  auto NewView = OutRebound.RestoreIRListView();
  auto* NewHdr = NewView.GetHeader();
  if (!NewHdr) {
    return false;
  }
  NewHdr->OriginalRIP = TargetEntryPC;
  if (OutAudit) {
    OutAudit->FinalizeMs += AuditMs(TFin0, std::chrono::steady_clock::now());
  }
  return true;
}

uint8_t CapturedIRListSnapshot::ComputeRebindPolicyMaskFromView(
    const FEXCore::IR::IRListView& IRView,
    uint64_t ExpectedEntryPC,
    bool AllowExact64Call,
    bool HasPage2,
    bool AllowSyscall) noexcept {
  // Single IR walk using the widest allowed policy for this entry kind; exact
  // sub-tier eligibility is derived directly from provenance counts.
  // AllowSyscall (default false) unlocks ONLY PC-independent OP_WASMSYSCALL/
  // OP_SYSCALL under the dedicated kRebindMaskPieExact64Syscall bit (Z3 W499);
  // OP_THUNK, OP_CALLBACKRETURN, OP_THREADREMOVECODEENTRY, and BudgetProof remain fail-closed.
  const bool OptSyscall = AllowExact64Call && AllowSyscall;
  const FrontendPCRebindPolicy WidestPol{true, AllowExact64Call, OptSyscall};
  const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(IRView, ExpectedEntryPC, WidestPol);
  if (!Rep.Rebindable) {
    return kRebindMaskNone;
  }
  if (!AllowExact64Call && Rep.NumCallExits > 0U) {
    return kRebindMaskNone;
  }
  if (Rep.NumWasmSyscalls > 0U) {
    return OptSyscall ? kRebindMaskPieExact64Syscall : kRebindMaskNone;
  }
  uint8_t Mask = kRebindMaskPieExact64;
  if (OptSyscall) {
    Mask |= kRebindMaskPieExact64Syscall;
  }
  if (Rep.NumCallExits == 0U) {
    Mask |= kRebindMaskPieRipRel;
    if (!HasPage2 && Rep.NumRipRelDataRefs == 0U && Rep.NumEntrypointOffsets == 0U) {
      Mask |= kRebindMaskStrict;
    }
  }
  return Mask;
}

uint8_t CapturedIRListSnapshot::PrecomputeRebindPolicyMask(uint64_t ExpectedEntryPC,
                                                           bool AllowExact64Call,
                                                           bool HasPage2,
                                                           bool AllowSyscall) noexcept {
  ProvenRebindPolicyMask = kRebindMaskNone;
  ProvenRebindSourcePC = 0ULL;
  if (!IsValid() || HasTrailingPartialInsn || CallSiteInsns != 0U) {
    return kRebindMaskNone;
  }
  const auto IRV = RestoreIRListView();
  const uint8_t Mask =
      ComputeRebindPolicyMaskFromView(IRV, ExpectedEntryPC, AllowExact64Call, HasPage2, AllowSyscall);
  ProvenRebindPolicyMask = Mask;
  if (Mask != kRebindMaskNone) {
    ProvenRebindSourcePC = ExpectedEntryPC;
  }
  return Mask;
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

ColdProbeFallbackReuseSession::ColdProbeFallbackReuseSession(size_t MaxEntries,
                                                             size_t MaxTotalBytes) noexcept
    : MaxEntries_(MaxEntries), MaxTotalBytes_(MaxTotalBytes) {}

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

bool ColdProbeFallbackReuseSession::HasEntryOnPage(uint64_t Address) const noexcept {
  if (ActiveCount_ == 0U) {
    return false;
  }
  if (PageBloomSaturated_) {
    return true;
  }
  const uint32_t Bit = ColdFrontendReuseCache::PageBloomBit(Address);
  return ((PageBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL;
}

void ColdProbeFallbackReuseSession::SetPcBloomBit(uint64_t EntryPC) noexcept {
  const uint32_t B1 = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
  const uint32_t B2 = ColdFrontendReuseCache::GuestPCBloomBit2(EntryPC);
  PcBloom_[B1 >> 6] |= (1ULL << (B1 & 63U));
  PcBloom_[B2 >> 6] |= (1ULL << (B2 & 63U));
}

void ColdProbeFallbackReuseSession::SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept {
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
    const uint32_t Bit = ColdFrontendReuseCache::PageBloomBit(Pg << 12);
    PageBloom_[Bit >> 6] |= (1ULL << (Bit & 63U));
  }
}

void ColdProbeFallbackReuseSession::SetPageBloomForKey(const ColdFrontendReuseKey& Key) noexcept {
  SetPageBloomForRange(Key.EntryPC, 1ULL);
  SetPageBloomForRange(Key.BasePC, Key.RegionCodeSize);
  if (Key.HasPage2) {
    SetPageBloomForRange(Key.Page2Base, Key.Page2Size);
  }
}

bool ColdProbeFallbackReuseSession::PageRangeMayHit(uint64_t Base, uint64_t Size) const noexcept {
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
    const uint32_t Bit = ColdFrontendReuseCache::PageBloomBit(Pg << 12);
    if (((PageBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL) {
      return true;
    }
  }
  return false;
}

void ColdProbeFallbackReuseSession::RefreshAllBlooms() noexcept {
  RebuildFilters();
  if (EnableDiffPCIndex_) {
    RebuildPrefixFilters();
  }
  EvictsSinceBloomRefresh_ = 0U;
  ++BloomRefreshCount_;
}

void ColdProbeFallbackReuseSession::RebuildFilters() noexcept {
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

void ColdProbeFallbackReuseSession::IndexInsert(uint32_t SlotIdx) noexcept {
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[SlotIdx].Data.Key.EntryPC)) & Mask;
  while (PcIndex_[Pos] != kInvalidSlotIdx) {
    Pos = (Pos + 1U) & Mask;
  }
  PcIndex_[Pos] = SlotIdx;
  if (Slots_[SlotIdx].PCRebindable && !ContentIndex_.empty()) {
    ContentIndexInsert(SlotIdx);
  }
  if ((Slots_[SlotIdx].PCRebindable || Slots_[SlotIdx].PCRebindablePIE) &&
      Slots_[SlotIdx].EntryByteLen > 0U && !Prefix4Index_.empty()) {
    const uint8_t Tier = Slots_[SlotIdx].PrefixTier;
    if (Tier >= 1U) {
      Prefix4IndexInsert(SlotIdx);
      Bloom16KSet(Prefix4Bloom_, Slots_[SlotIdx].Prefix4Hash);
      if (Tier == 3U) {
        Bloom16KSet(RawPrefix16Bloom_, Slots_[SlotIdx].RawPrefixHash);
      } else {
        const uint32_t RBit = RawTierBloomBitFromHash(Slots_[SlotIdx].RawPrefixHash);
        if (Tier == 2U) { RawPrefix8Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
        else { RawPrefix4Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
      }
    } else {
      const uint8_t B = Slots_[SlotIdx].FirstByte;
      ShortFirstByteMask_[B >> 6] |= (1ULL << (B & 63U));
      ++ShortRebindableCount_;
    }
    ++TierCounts_[Tier];
    ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
    if (Slots_[SlotIdx].Data.Key.HasPage2 && !Slots_[SlotIdx].Data.Key.Compat32) {
      ++HasPage2Count_;
      Page2ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
      if (Tier >= 1U) {
        const uint32_t P2B = Page2Prefix4Bit(Slots_[SlotIdx].Prefix4Bytes);
        Page2Prefix4Bloom_[P2B >> 6] |= (1ULL << (P2B & 63U));
      }
    }
  }
}

void ColdProbeFallbackReuseSession::Prefix4IndexInsert(uint32_t SlotIdx) noexcept {
  if (Prefix4Index_.empty() || Slots_[SlotIdx].EntryByteLen < 4U) {
    return;
  }
  const size_t Mask = Prefix4Index_.size() - 1U;
  const uint64_t H = Slots_[SlotIdx].Prefix4Hash;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(H)) & Mask;
  while (Prefix4Index_[Pos].SlotIdx != kInvalidSlotIdx) {
    Pos = (Pos + 1U) & Mask;
  }
  Prefix4Index_[Pos] = {SlotIdx, PackPrefixTag(Slots_[SlotIdx].PrefixTier, H)};
}

void ColdProbeFallbackReuseSession::Prefix4IndexErase(uint32_t SlotIdx,
                                                      uint64_t OldPrefix4Hash) noexcept {
  if (Prefix4Index_.empty()) {
    return;
  }
  const size_t Mask = Prefix4Index_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(OldPrefix4Hash)) & Mask;
  bool Found = false;
  for (size_t Step = 0; Step < Prefix4Index_.size(); ++Step) {
    const uint32_t CurVal = Prefix4Index_[Pos].SlotIdx;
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
  size_t Empty = Pos;
  size_t Cur = (Empty + 1U) & Mask;
  while (Prefix4Index_[Cur].SlotIdx != kInvalidSlotIdx) {
    const PrefixBucket Cand = Prefix4Index_[Cur];
    const size_t Home = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[Cand.SlotIdx].Prefix4Hash)) & Mask;
    const size_t DistCur = (Cur - Home) & Mask;
    const size_t DistEmpty = (Cur - Empty) & Mask;
    if (DistCur >= DistEmpty) {
      Prefix4Index_[Empty] = Cand;
      Empty = Cur;
    }
    Cur = (Cur + 1U) & Mask;
  }
  Prefix4Index_[Empty] = PrefixBucket{};
}

void ColdProbeFallbackReuseSession::RebuildPrefixFilters() noexcept {
  std::memset(Prefix4Bloom_, 0, sizeof(Prefix4Bloom_));
  std::memset(RawPrefix16Bloom_, 0, sizeof(RawPrefix16Bloom_));
  std::memset(RawPrefix8Bloom_, 0, sizeof(RawPrefix8Bloom_));
  std::memset(RawPrefix4Bloom_, 0, sizeof(RawPrefix4Bloom_));
  std::memset(Page2Prefix4Bloom_, 0, sizeof(Page2Prefix4Bloom_));
  std::memset(ShortFirstByteMask_, 0, sizeof(ShortFirstByteMask_));
  std::memset(TierCounts_, 0, sizeof(TierCounts_));
  ActiveLenClasses_ = 0U;
  Page2ActiveLenClasses_ = 0U;
  ShortRebindableCount_ = 0U;
  HasPage2Count_ = 0U;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    const auto& N = Slots_[Idx];
    if (!(N.PCRebindable || N.PCRebindablePIE) || N.EntryByteLen == 0U) {
      continue;
    }
    const uint8_t Tier = N.PrefixTier;
    if (Tier >= 1U) {
      Bloom16KSet(Prefix4Bloom_, N.Prefix4Hash);
      if (Tier == 3U) {
        Bloom16KSet(RawPrefix16Bloom_, N.RawPrefixHash);
      } else {
        const uint32_t RBit = RawTierBloomBitFromHash(N.RawPrefixHash);
        if (Tier == 2U) { RawPrefix8Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
        else { RawPrefix4Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
      }
    } else {
      const uint8_t B = N.FirstByte;
      ShortFirstByteMask_[B >> 6] |= (1ULL << (B & 63U));
      ++ShortRebindableCount_;
    }
    ++TierCounts_[Tier];
    ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
    if (N.Data.Key.HasPage2 && !N.Data.Key.Compat32) {
      ++HasPage2Count_;
      Page2ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
      if (Tier >= 1U) {
        const uint32_t P2B = Page2Prefix4Bit(N.Prefix4Bytes);
        Page2Prefix4Bloom_[P2B >> 6] |= (1ULL << (P2B & 63U));
      }
    }
  }
}

void ColdProbeFallbackReuseSession::ContentIndexInsert(uint32_t SlotIdx) noexcept {
  if (ContentIndex_.empty() || !Slots_[SlotIdx].PCRebindable) {
    return;
  }
  const size_t Mask = ContentIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[SlotIdx].ContentHash)) & Mask;
  while (ContentIndex_[Pos] != kInvalidSlotIdx) {
    Pos = (Pos + 1U) & Mask;
  }
  ContentIndex_[Pos] = SlotIdx;
}

void ColdProbeFallbackReuseSession::ContentIndexErase(uint32_t SlotIdx,
                                                      uint64_t OldContentHash) noexcept {
  if (ContentIndex_.empty()) {
    return;
  }
  const size_t Mask = ContentIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(OldContentHash)) & Mask;
  bool Found = false;
  for (size_t Step = 0; Step < ContentIndex_.size(); ++Step) {
    const uint32_t CurVal = ContentIndex_[Pos];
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
  size_t Empty = Pos;
  size_t Cur = (Empty + 1U) & Mask;
  while (ContentIndex_[Cur] != kInvalidSlotIdx) {
    const uint32_t Cand = ContentIndex_[Cur];
    const size_t Home = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[Cand].ContentHash)) & Mask;
    const size_t DistCur = (Cur - Home) & Mask;
    const size_t DistEmpty = (Cur - Empty) & Mask;
    if (DistCur >= DistEmpty) {
      ContentIndex_[Empty] = Cand;
      Empty = Cur;
    }
    Cur = (Cur + 1U) & Mask;
  }
  ContentIndex_[Empty] = kInvalidSlotIdx;
}

void ColdProbeFallbackReuseSession::IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept {
  if (Slots_[SlotIdx].PCRebindable) {
    ContentIndexErase(SlotIdx, Slots_[SlotIdx].ContentHash);
  }
  if ((Slots_[SlotIdx].PCRebindable || Slots_[SlotIdx].PCRebindablePIE) &&
      Slots_[SlotIdx].EntryByteLen > 0U) {
    const uint8_t Tier = Slots_[SlotIdx].PrefixTier;
    if (Tier >= 1U) {
      Prefix4IndexErase(SlotIdx, Slots_[SlotIdx].Prefix4Hash);
    } else if (ShortRebindableCount_ > 0U) {
      --ShortRebindableCount_;
    }
    if (TierCounts_[Tier] > 0U) {
      --TierCounts_[Tier];
      if (TierCounts_[Tier] == 0U) {
        ActiveLenClasses_ &= static_cast<uint8_t>(~(1U << Tier));
      }
    }
    if (Slots_[SlotIdx].Data.Key.HasPage2 && !Slots_[SlotIdx].Data.Key.Compat32 && HasPage2Count_ > 0U) {
      --HasPage2Count_;
    }
  }
  if (PcIndex_.empty()) {
    return;
  }
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(OldEntryPC)) & Mask;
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
  size_t Empty = Pos;
  size_t Cur = (Empty + 1U) & Mask;
  while (PcIndex_[Cur] != kInvalidSlotIdx) {
    const uint32_t Cand = PcIndex_[Cur];
    const size_t Home = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[Cand].Data.Key.EntryPC)) & Mask;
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

void ColdProbeFallbackReuseSession::RebuildIndex() noexcept {
  if (!PcIndex_.empty()) {
    for (auto& V : PcIndex_) {
      V = kInvalidSlotIdx;
    }
  }
  if (!ContentIndex_.empty()) {
    for (auto& V : ContentIndex_) {
      V = kInvalidSlotIdx;
    }
  }
  if (!Prefix4Index_.empty()) {
    for (auto& V : Prefix4Index_) {
      V = PrefixBucket{};
    }
  }
  std::memset(Prefix4Bloom_, 0, sizeof(Prefix4Bloom_));
  std::memset(RawPrefix16Bloom_, 0, sizeof(RawPrefix16Bloom_));
  std::memset(RawPrefix8Bloom_, 0, sizeof(RawPrefix8Bloom_));
  std::memset(RawPrefix4Bloom_, 0, sizeof(RawPrefix4Bloom_));
  std::memset(Page2Prefix4Bloom_, 0, sizeof(Page2Prefix4Bloom_));
  std::memset(ShortFirstByteMask_, 0, sizeof(ShortFirstByteMask_));
  std::memset(TierCounts_, 0, sizeof(TierCounts_));
  ActiveLenClasses_ = 0U;
  Page2ActiveLenClasses_ = 0U;
  ShortRebindableCount_ = 0U;
  HasPage2Count_ = 0U;
  if (PcIndex_.empty()) {
    return;
  }
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdProbeFallbackReuseSession::ReserveIndexCapacityForBatch(size_t AddEntries) {
  const size_t TargetActive = std::min<size_t>(
      MaxEntries_,
      (AddEntries > std::numeric_limits<size_t>::max() - ActiveCount_)
          ? MaxEntries_
          : (ActiveCount_ + AddEntries));
  if (Slots_.capacity() < TargetActive) {
    Slots_.reserve(TargetActive);
  }
  const size_t NeedIdx = (TargetActive + 1U) * 2U;
  if (!PcIndex_.empty() && NeedIdx <= PcIndex_.size()) {
    return;
  }
  size_t NewSize = PcIndex_.empty() ? 16U : PcIndex_.size();
  while (NewSize < NeedIdx) {
    NewSize *= 2U;
  }
  PcIndex_.assign(NewSize, kInvalidSlotIdx);
  if (EnableDiffPCIndex_) {
    ContentIndex_.assign(NewSize, kInvalidSlotIdx);
    Prefix4Index_.assign(NewSize, PrefixBucket{});
  }
  if (ActiveCount_ == 0U) {
    return;
  }
  std::memset(Prefix4Bloom_, 0, sizeof(Prefix4Bloom_));
  std::memset(RawPrefix16Bloom_, 0, sizeof(RawPrefix16Bloom_));
  std::memset(RawPrefix8Bloom_, 0, sizeof(RawPrefix8Bloom_));
  std::memset(RawPrefix4Bloom_, 0, sizeof(RawPrefix4Bloom_));
  std::memset(Page2Prefix4Bloom_, 0, sizeof(Page2Prefix4Bloom_));
  std::memset(ShortFirstByteMask_, 0, sizeof(ShortFirstByteMask_));
  std::memset(TierCounts_, 0, sizeof(TierCounts_));
  ActiveLenClasses_ = 0U;
  Page2ActiveLenClasses_ = 0U;
  ShortRebindableCount_ = 0U;
  HasPage2Count_ = 0U;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdProbeFallbackReuseSession::EnsureIndexCapacity() {
  if (PcIndex_.empty()) {
    size_t InitSize = 16U;
    const size_t Target = std::min<size_t>(MaxEntries_ * 2U, 128U);
    while (InitSize < Target) {
      InitSize *= 2U;
    }
    PcIndex_.assign(InitSize, kInvalidSlotIdx);
    if (EnableDiffPCIndex_) {
      ContentIndex_.assign(InitSize, kInvalidSlotIdx);
      Prefix4Index_.assign(InitSize, PrefixBucket{});
    }
    return;
  }
  if ((ActiveCount_ + 1U) * 2U <= PcIndex_.size()) {
    return;
  }
  const size_t NewSize = PcIndex_.size() * 2U;
  PcIndex_.assign(NewSize, kInvalidSlotIdx);
  if (EnableDiffPCIndex_) {
    ContentIndex_.assign(NewSize, kInvalidSlotIdx);
    Prefix4Index_.assign(NewSize, PrefixBucket{});
  }
  std::memset(Prefix4Bloom_, 0, sizeof(Prefix4Bloom_));
  std::memset(RawPrefix16Bloom_, 0, sizeof(RawPrefix16Bloom_));
  std::memset(RawPrefix8Bloom_, 0, sizeof(RawPrefix8Bloom_));
  std::memset(RawPrefix4Bloom_, 0, sizeof(RawPrefix4Bloom_));
  std::memset(Page2Prefix4Bloom_, 0, sizeof(Page2Prefix4Bloom_));
  std::memset(ShortFirstByteMask_, 0, sizeof(ShortFirstByteMask_));
  std::memset(TierCounts_, 0, sizeof(TierCounts_));
  ActiveLenClasses_ = 0U;
  Page2ActiveLenClasses_ = 0U;
  ShortRebindableCount_ = 0U;
  HasPage2Count_ = 0U;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdProbeFallbackReuseSession::UnlinkActive(uint32_t Idx) noexcept {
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

void ColdProbeFallbackReuseSession::PushFrontActive(uint32_t Idx) noexcept {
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

void ColdProbeFallbackReuseSession::MoveToFront(uint32_t Idx) noexcept {
  if (Idx == Head_) {
    return;
  }
  UnlinkActive(Idx);
  PushFrontActive(Idx);
}

uint32_t ColdProbeFallbackReuseSession::SelectEvictionVictim(uint32_t ExcludeIdx) noexcept {
  uint32_t Cand = (Tail_ == ExcludeIdx && Tail_ != kInvalidSlotIdx)
                      ? Slots_[Tail_].Prev
                      : Tail_;
  if (!ScanResistantEviction_) {
    return Cand;
  }
  const uint32_t MaxScan = static_cast<uint32_t>(
      std::min<size_t>(ActiveCount_, kMaxScanResistantSteps));
  uint32_t BestIdx = kInvalidSlotIdx;
  uint8_t BestTok = 0xFFU;
  for (uint32_t Step = 0U; Step < MaxScan && Cand != kInvalidSlotIdx; ++Step) {
    if (Cand == ExcludeIdx) {
      Cand = Slots_[Cand].Prev;
      continue;
    }
    const uint8_t Tok = Slots_[Cand].ReuseToken;
    if (Tok == 0U) {
      return Cand;
    }
    if (Tok < BestTok) {
      BestTok = Tok;
      BestIdx = Cand;
    }
    --Slots_[Cand].ReuseToken;
    const uint32_t NextCand = Slots_[Cand].Prev;
    MoveToFront(Cand);
    ++CacheStats_.SecondChancePromotions;
    Cand = (NextCand == ExcludeIdx && NextCand != kInvalidSlotIdx)
               ? Slots_[NextCand].Prev
               : NextCand;
  }
  if (BestIdx != kInvalidSlotIdx) {
    return BestIdx;
  }
  if (Cand != kInvalidSlotIdx && Cand != ExcludeIdx) {
    return Cand;
  }
  if (Tail_ != ExcludeIdx && Tail_ != kInvalidSlotIdx) {
    return Tail_;
  }
  return (Tail_ != kInvalidSlotIdx) ? Slots_[Tail_].Prev : kInvalidSlotIdx;
}

void ColdProbeFallbackReuseSession::ClearAndRecycleNoRebuild(uint32_t Idx) noexcept {
  EvictHotForSlot(Idx);
  auto& N = Slots_[Idx];
  if (!N.Active) {
    return;
  }
  UnlinkActive(Idx);
  N.Active = false;
  N.ReuseToken = 0U;
  --ActiveCount_;
  TotalStorageBytes_ = (TotalStorageBytes_ >= N.Data.Snapshot.CompactUsedBytes)
      ? (TotalStorageBytes_ - N.Data.Snapshot.CompactUsedBytes) : 0U;
  N.Page1SpanSliced = false;
  N.Page2SpanSliced = false;
  N.PCRebindable = false;
  N.PCRebindablePIE = false;
  N.Page1SpanOffset = 0U;
  N.Page2SpanOffset = 0U;
  N.InsertSeq = 0ULL;
  N.BytesHash = 0ULL;
  N.Page2BytesHash = 0ULL;
  N.ContentHash = 0ULL;
  N.Prefix4Hash = 0ULL;
  N.RawPrefixHash = 0ULL;
  N.Prefix4Bytes = 0U;
  N.InMemLZBytes = 0U;
  ReleaseGuestBlob(N.P1PoolIdx);
  ReleaseGuestBlob(N.P2PoolIdx);
  ReleaseImportSlab(N.SlabIdx);
  N.EntryByteLen = 0U;
  N.PrefixTier = 0U;
  N.FirstByte = 0U;
  auto& D = N.Data;
  D.Key.GuestBytes.clear();
  D.MetaView = {};
  D.Snapshot.SlabBase = nullptr;
  D.Snapshot.CompactUsedBytes = 0;
  D.Snapshot.GuestBytesSize = 0;
  D.Snapshot.Page2BytesSize = 0;
  D.Snapshot.DataOffset = 0;
  D.Snapshot.ListOffset = 0;
  D.Snapshot.DataSize = 0;
  D.Snapshot.ListSize = 0;
  D.Snapshot.WasPostRA = false;
  D.Snapshot.MultiblockClosed = false;
  D.Snapshot.ProducerMaxInstructions = 0;
  D.Snapshot.CallSiteInsns = 0;
  D.Snapshot.CallSiteBytes = 0;
  D.Snapshot.CallSiteTarget = 0;
  D.Snapshot.SnapshotMarkerFlags = kSnapshotMarkerNone;
  D.Snapshot.ProvenRebindPolicyMask = CapturedIRListSnapshot::kRebindMaskNone;
  D.Snapshot.ProvenRebindSourcePC = 0ULL;
  N.Next = FreeHead_;
  FreeHead_ = Idx;
  if (Idx == LastDeclinedSlotIdx_) {
    LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  }
}

void ColdProbeFallbackReuseSession::ClearAndRecycle(uint32_t Idx, uint64_t OldEntryPC) noexcept {
  IndexErase(Idx, OldEntryPC);
  ClearAndRecycleNoRebuild(Idx);
  RebuildFilters();
}

uint32_t ColdProbeFallbackReuseSession::FindBestCandidate(const ColdFrontendReuseKeyView& Query,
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
  bool SawSameSessionMismatch = false;
  ReuseRejectReason SameSessionReason = ReuseRejectReason::CacheMiss;
  uint32_t OtherSessionIdx = kInvalidSlotIdx;
  uint32_t BestCrossModeIdx = kInvalidSlotIdx;
  if (EntryBloom) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Query.EntryPC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& D = Slots_[Idx].Data;
      if (D.Key.EntryPC != Query.EntryPC) {
        continue;
      }
      if (D.Key.SessionId != Query.SessionId) {
        if (OtherSessionIdx == kInvalidSlotIdx) {
          OtherSessionIdx = Idx;
        }
        continue;
      }
      const uint8_t* StoredBytes = D.Snapshot.HasCompactStorage() ? SlotP1Ptr(Slots_[Idx])
                                                                  : D.Key.GuestBytes.data();
      const size_t StoredLen = D.Snapshot.HasCompactStorage() ? D.Snapshot.GuestBytesSize
                                                              : D.Key.GuestBytes.size();
      ReuseRejectReason Reason = ColdFrontendReuseCache::ValidateMatchViewWithBytes(
          D.Key, StoredBytes, StoredLen, Query, AllowCommonFrontend, &D.MetaView,
          Slots_[Idx].BytesHash, 0ULL, Slots_[Idx].Page1SpanSliced, Slots_[Idx].Page1SpanOffset,
          Slots_[Idx].Page2SpanSliced);
      if (Reason == ReuseRejectReason::None && D.Key.HasPage2 &&
          (D.Snapshot.Page2BytesSize > 0U || Query.Page2BytesSize > 0U)) {
        const uint8_t* StoredP2 = SlotP2Ptr(Slots_[Idx]);
        const size_t StoredP2Len = D.Snapshot.Page2BytesSize;
        if (Slots_[Idx].Page2SpanSliced) {
          const uint64_t Off2 = static_cast<uint64_t>(Slots_[Idx].Page2SpanOffset);
          if (StoredP2Len == 0U || Off2 > std::numeric_limits<uint64_t>::max() - D.Key.Page2Base) {
            Reason = ReuseRejectReason::BoundaryMismatch;
          } else {
            const uint64_t P2StartPC = D.Key.Page2Base + Off2;
            if ((Query.Page2Base & ~4095ULL) != (P2StartPC & ~4095ULL) ||
                Query.Page2Base > P2StartPC ||
                (P2StartPC - Query.Page2Base) > static_cast<uint64_t>(Query.Page2BytesSize) ||
                static_cast<uint64_t>(StoredP2Len) >
                    static_cast<uint64_t>(Query.Page2BytesSize) - (P2StartPC - Query.Page2Base)) {
              Reason = ReuseRejectReason::BoundaryMismatch;
            } else if (StoredP2 == nullptr || Query.Page2BytesPtr == nullptr ||
                       std::memcmp(StoredP2, Query.Page2BytesPtr + (P2StartPC - Query.Page2Base),
                                   StoredP2Len) != 0) {
              Reason = ReuseRejectReason::BytesMismatch;
            }
          }
        } else if (StoredP2Len != Query.Page2BytesSize ||
                   StoredP2 == nullptr || Query.Page2BytesPtr == nullptr ||
                   std::memcmp(StoredP2, Query.Page2BytesPtr, Query.Page2BytesSize) != 0) {
          Reason = ReuseRejectReason::BytesMismatch;
        }
      }
      if (Reason == ReuseRejectReason::None) {
        if (D.Key.RegionKind == Query.RegionKind &&
            D.Key.EnableMultiblock == Query.EnableMultiblock &&
            D.Key.MaxInstructions == Query.MaxInstructions) {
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
      const auto& D = Slots_[OtherSessionIdx].Data;
      const uint8_t* StoredBytes = D.Snapshot.HasCompactStorage() ? D.Snapshot.CompactBase()
                                                                  : D.Key.GuestBytes.data();
      const size_t StoredLen = D.Snapshot.HasCompactStorage() ? D.Snapshot.GuestBytesSize
                                                              : D.Key.GuestBytes.size();
      OutReason = ColdFrontendReuseCache::ValidateMatchViewWithBytes(
          D.Key, StoredBytes, StoredLen, Query, AllowCommonFrontend, &D.MetaView,
          Slots_[OtherSessionIdx].BytesHash, 0ULL, Slots_[OtherSessionIdx].Page1SpanSliced,
          Slots_[OtherSessionIdx].Page1SpanOffset);
      return kInvalidSlotIdx;
    }
  }
  if (BaseBloom && Query.BasePC != Query.EntryPC) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Query.BasePC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& D = Slots_[Idx].Data;
      if (D.Key.SessionId == Query.SessionId && D.Key.BasePC == Query.BasePC) {
        const uint8_t* StoredBytes = D.Snapshot.HasCompactStorage() ? D.Snapshot.CompactBase()
                                                                    : D.Key.GuestBytes.data();
        const size_t StoredLen = D.Snapshot.HasCompactStorage() ? D.Snapshot.GuestBytesSize
                                                                : D.Key.GuestBytes.size();
        OutReason = ColdFrontendReuseCache::ValidateMatchViewWithBytes(
            D.Key, StoredBytes, StoredLen, Query, AllowCommonFrontend, &D.MetaView,
            Slots_[Idx].BytesHash, 0ULL, Slots_[Idx].Page1SpanSliced, Slots_[Idx].Page1SpanOffset);
        return kInvalidSlotIdx;
      }
    }
  }
  return kInvalidSlotIdx;
}

bool ColdProbeFallbackReuseSession::RecordDeclinedColdProbe(
    const ColdFrontendReuseKey& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta) {
  return RecordDeclinedColdProbeView(MakeKeyView(Key), IRView, Meta);
}

bool ColdProbeFallbackReuseSession::RecordExactFrontendView(
    const ColdFrontendReuseKeyView& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta) {
  return RecordExactFrontendViewImpl(Key, IRView, Meta, true);
}

bool ColdProbeFallbackReuseSession::RecordExactFrontendViewImpl(
    const ColdFrontendReuseKeyView& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta,
    bool IsExactStore) {
  if (Key.SnapshotLimitDowngradedFrom != 0U &&
      (Key.TrapFlagOrSingleStep || Key.MaxInstructions >= Key.SnapshotLimitDowngradedFrom)) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  // Enforce strict role/multiblock consistency and mandatory Page2 bytes on HasPage2.
  if (MaxEntries_ == 0U ||
      (Key.RegionKind == FrontendRegionKind::MultiBlockJIT && !Key.EnableMultiblock) ||
      (Key.RegionKind != FrontendRegionKind::MultiBlockJIT && Key.EnableMultiblock)) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  // Require full Page2 bytes for MultiBlockJIT HasPage2 entries (and whenever
  // Page2BytesSize is supplied). Legacy SingleBlockColdProbe metadata-only
  // HasPage2 remains accepted (and stays strictly rejected by BudgetProof).
  const bool RequirePage2Bytes =
      Key.RegionKind == FrontendRegionKind::MultiBlockJIT || Key.Page2BytesSize > 0U;
  if (Key.HasPage2 && RequirePage2Bytes &&
      (Key.Page2Size == 0U || Key.Page2BytesPtr == nullptr ||
       static_cast<uint64_t>(Key.Page2BytesSize) != Key.Page2Size)) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  if (!ColdFrontendReuseCache::IsKeyViewWellFormed(Key) ||
      Meta.PageAuthFlags != Key.PageAuthFlags ||
      Meta.CodePageEpoch != Key.CodePageEpoch ||
      Meta.SessionId != Key.SessionId ||
      Meta.DecodedBytes != Key.DecodedBytes ||
      Meta.MultiblockClosed != Key.MultiblockClosed ||
      (Meta.ProducerMaxInstructions != 0U &&
       (Key.RegionKind != FrontendRegionKind::SingleBlockColdProbe ||
        Key.EnableMultiblock ||
        Meta.ProducerMaxInstructions != Key.MaxInstructions ||
        !Key.BudgetContextSafe ||
        !CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
             IRView, Key.BasePC, Key.RegionCodeSize, Key.HasPage2)
             .TerminalExitForBudgetProof))) {
    ++SessionStats_.ProducerRejects;
    return false;
  }

  // Validate geometry and compute exact byte footprint BEFORE evicting anything
  // so malformed or oversized entries fail closed without disturbing cached state.
  if (MaxTotalBytes_ == 0U ||
      !ValidateBufferGeometry(IRView.GetData(), IRView.GetDataSize(),
                              IRView.GetListData(), IRView.GetListSize())) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  const size_t StorePage1Off =
      (Key.ProvenPage1SpanBytes > 0U) ? static_cast<size_t>(Key.ProvenPage1Offset) : 0U;
  const size_t StorePage1Len =
      (Key.ProvenPage1SpanBytes > 0U) ? static_cast<size_t>(Key.ProvenPage1SpanBytes) : Key.GuestBytesSize;
  const bool Page1SpanSliced =
      (Key.ProvenPage1SpanBytes > 0U) && (StorePage1Off > 0U || StorePage1Len < Key.GuestBytesSize);
  const size_t StorePage2Off =
      (Key.HasPage2 && Key.ProvenPage2SpanBytes > 0U)
          ? static_cast<size_t>(Key.ProvenPage2Offset)
          : 0U;
  const size_t StorePage2Len =
      (Key.HasPage2 && Key.ProvenPage2SpanBytes > 0U)
          ? static_cast<size_t>(Key.ProvenPage2SpanBytes)
          : Key.Page2BytesSize;
  const bool Page2SpanSliced =
      (Key.HasPage2 && Key.ProvenPage2SpanBytes > 0U) &&
      (StorePage2Off > 0U || StorePage2Len < Key.Page2BytesSize);
  const uint8_t* StorePage1Ptr =
      (StorePage1Len > 0U && Key.GuestBytesPtr != nullptr) ? (Key.GuestBytesPtr + StorePage1Off) : nullptr;
  const uint8_t* StorePage2Ptr =
      (StorePage2Len > 0U && Key.Page2BytesPtr != nullptr) ? (Key.Page2BytesPtr + StorePage2Off) : nullptr;
  if (StorePage1Len > CapturedIRListSnapshot::kMaxDataBytes ||
      StorePage2Len > CapturedIRListSnapshot::kMaxDataBytes) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  const size_t NeedDataOff = AlignUp16(StorePage1Len + StorePage2Len);
  const size_t NeedDataAligned = AlignUp16(IRView.GetDataSize());
  if (NeedDataOff > std::numeric_limits<size_t>::max() - NeedDataAligned ||
      NeedDataOff + NeedDataAligned > std::numeric_limits<size_t>::max() - IRView.GetListSize()) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  size_t NeedBytes = NeedDataOff + NeedDataAligned + IRView.GetListSize();
  size_t PreCompLen = 0U;
  bool UseLZSlot = false;
  if (EnableInMemoryLZ_ &&
      (IRView.GetDataSize() + IRView.GetListSize()) >= MinLZRawBytes_ &&
      CompressRawIRIntoScratch(
          reinterpret_cast<const uint8_t*>(IRView.GetData()), IRView.GetDataSize(),
          reinterpret_cast<const uint8_t*>(IRView.GetListData()), IRView.GetListSize(),
          PreCompLen)) {
    const size_t RawIRBytes = IRView.GetDataSize() + IRView.GetListSize();
    const size_t LZTotal = PreCompLen;
    if (LZTotal < NeedBytes &&
        static_cast<uint64_t>(PreCompLen) * 100ULL <=
            static_cast<uint64_t>(RawIRBytes) * static_cast<uint64_t>(MaxLZCompPct_)) {
      NeedBytes = LZTotal;
      UseLZSlot = true;
    }
  }
  if (NeedBytes > MaxSingleEntryBytes_ || NeedBytes > MaxTotalBytes_) {
    ++SessionStats_.ProducerRejects;
    return false;
  }

  const uintptr_t EntryData__ = IRView.GetData();
  const uintptr_t EntryList__ = IRView.GetListData();
  auto ChkIR__ = [&](const char* Stage, uint32_t Tgt, bool Rep, bool Ev) noexcept {
    const auto* H = IRView.GetHeader();
    if (!H || !H->PostRA) {
      std::fprintf(
          stderr,
          "wafex-rec-bisect: %s tgt=%u rep=%u ev=%u act=%zu max=%zu tbytes=%zu need=%zu pc=0x%llx data=%p list=%p hdr=%p op=%u postra=%u blk=%u rip=0x%llx p1=%zu+%zu p2=%zu+%zu slots=%p pcidx=%p cidx=%p p4idx=%p cs=%p ccap=%zu\n",
          Stage, Tgt, Rep ? 1U : 0U, Ev ? 1U : 0U, ActiveCount_, MaxEntries_,
          TotalStorageBytes_, NeedBytes, static_cast<unsigned long long>(Key.EntryPC),
          reinterpret_cast<const void*>(EntryData__), reinterpret_cast<const void*>(EntryList__),
          static_cast<const void*>(H), H ? static_cast<unsigned>(H->Header.Op) : 0U,
          H ? static_cast<unsigned>(H->PostRA) : 0U, H ? H->BlockCount : 0U,
          static_cast<unsigned long long>(H ? H->OriginalRIP : 0ULL),
          StorePage1Off, StorePage1Len, StorePage2Off, StorePage2Len,
          static_cast<const void*>(Slots_.data()),
          static_cast<const void*>(PcIndex_.data()),
          static_cast<const void*>(ContentIndex_.data()),
          static_cast<const void*>(Prefix4Index_.data()),
          (Tgt < Slots_.size()) ? static_cast<const void*>(Slots_[Tgt].Data.Snapshot.CompactStorage.get()) : nullptr,
          (Tgt < Slots_.size()) ? Slots_[Tgt].Data.Snapshot.CompactCapacity : 0U);
      std::fflush(stderr);
    }
  };
  ChkIR__("entry", 0xFFFFFFFFU, false, false);

  uint32_t Target = kInvalidSlotIdx;
  bool ReplacingExisting = false;
  uint64_t OldEntryPC = Key.EntryPC;
  if (!PcIndex_.empty() && MayContainEntryPC(Key.EntryPC)) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Key.EntryPC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& K = Slots_[Idx].Data.Key;
      if (K.EntryPC == Key.EntryPC &&
          K.BasePC == Key.BasePC &&
          K.SessionId == Key.SessionId &&
          K.GuestArch == Key.GuestArch &&
          K.AddressMode == Key.AddressMode &&
          K.DispatchMode == Key.DispatchMode &&
          K.RegionKind == Key.RegionKind &&
          K.MaxInstructions == Key.MaxInstructions &&
          K.SnapshotLimitDowngradedFrom == Key.SnapshotLimitDowngradedFrom &&
          K.BudgetContextSafe == Key.BudgetContextSafe &&
          K.BudgetMemoryPages == Key.BudgetMemoryPages &&
          K.Compat32 == Key.Compat32 &&
          K.EnableMultiblock == Key.EnableMultiblock &&
          K.MultiblockClosed == Key.MultiblockClosed &&
          K.EnableTailChaining == Key.EnableTailChaining &&
          K.HoistFastMemHelpers == Key.HoistFastMemHelpers &&
          K.ElideStraightlineBudgetCheck == Key.ElideStraightlineBudgetCheck &&
          K.InlineExternalTLB == Key.InlineExternalTLB &&
          K.ReadOnlyMemory == Key.ReadOnlyMemory &&
          K.TrapFlagOrSingleStep == Key.TrapFlagOrSingleStep &&
          K.HasPage2 == Key.HasPage2 &&
          K.Page2Base == Key.Page2Base &&
          K.Page2Size == Key.Page2Size &&
          K.CodePageEpoch == Key.CodePageEpoch &&
          K.PageAuthFlags == Key.PageAuthFlags) {
        Target = Idx;
        OldEntryPC = K.EntryPC;
        ReplacingExisting = true;
        break;
      }
    }
  }
  bool Evicted = false;
  size_t OldTargetBytes = 0U;
  if (Target == kInvalidSlotIdx) {
    if (ActiveCount_ >= MaxEntries_ ||
        (ActiveCount_ > 0U && NeedBytes > MaxTotalBytes_ - TotalStorageBytes_)) {
      Target = SelectEvictionVictim();
      const bool ByteEvict = (ActiveCount_ < MaxEntries_);
      OldEntryPC = Slots_[Target].Data.Key.EntryPC;
      OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
      TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
          ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
      Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
      Slots_[Target].ReuseToken = 0U;
      IndexErase(Target, OldEntryPC);
      ++CacheStats_.Evictions;
      ++EvictsSinceBloomRefresh_;
      if (ByteEvict) {
        ++CacheStats_.ByteBudgetEvictions;
      }
      Evicted = true;
      MoveToFront(Target);
      while (ActiveCount_ > 1U && NeedBytes > MaxTotalBytes_ - TotalStorageBytes_) {
        const uint32_t ExtraIdx = SelectEvictionVictim(Target);
        if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) {
          break;
        }
        IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
        ClearAndRecycleNoRebuild(ExtraIdx);
        ++CacheStats_.Evictions;
        ++EvictsSinceBloomRefresh_;
        ++CacheStats_.ByteBudgetEvictions;
      }
    } else {
      EnsureIndexCapacity();
      if (FreeHead_ != kInvalidSlotIdx) {
        Target = FreeHead_;
        FreeHead_ = Slots_[Target].Next;
      } else {
        if (Slots_.size() >= kInvalidSlotIdx) {
          ++SessionStats_.ProducerRejects;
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
  } else {
    OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
    TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
        ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
    Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
    Slots_[Target].ReuseToken = 0U;
    MoveToFront(Target);
    while (ActiveCount_ > 1U && NeedBytes > MaxTotalBytes_ - TotalStorageBytes_) {
      const uint32_t ExtraIdx = SelectEvictionVictim(Target);
      if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) {
        break;
      }
      IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
      ClearAndRecycleNoRebuild(ExtraIdx);
      ++CacheStats_.Evictions;
      ++EvictsSinceBloomRefresh_;
      ++CacheStats_.ByteBudgetEvictions;
      Evicted = true;
    }
  }

  ChkIR__("after_evict", Target, ReplacingExisting, Evicted);
  auto& Dst = Slots_[Target].Data;
  Slots_[Target].InMemLZBytes = 0U;
  EvictHotForSlot(Target);
  ReleaseGuestBlob(Slots_[Target].P1PoolIdx);
  ReleaseGuestBlob(Slots_[Target].P2PoolIdx);
  ReleaseImportSlab(Slots_[Target].SlabIdx);
  Dst.Snapshot.SlabBase = nullptr;
  bool CaptureOk = false;
  bool HaveGuestHashes = false;
  uint64_t CachedH1 = 0ULL;
  uint64_t CachedH2 = 0ULL;
  if (UseLZSlot) {
    const bool WasPostRA = IRView.PostRA();
    const bool ProdOk = (Meta.ProducerMaxInstructions == 0U) ||
        (Meta.ProducerMaxInstructions == 32U && WasPostRA &&
         Meta.MultiblockClosed && !Meta.HasTrailingPartialInsn &&
         Meta.DecodedInstructions > 0U && Meta.DecodedInstructions < Meta.ProducerMaxInstructions);
    if (ProdOk && StorePage1Len <= CapturedIRListSnapshot::kMaxDataBytes &&
        StorePage2Len <= CapturedIRListSnapshot::kMaxDataBytes &&
        EnsureAlignedCapacity(Dst.Snapshot.CompactStorage, Dst.Snapshot.CompactCapacity, PreCompLen)) {
      CachedH1 = ColdFrontendReuseCache::HashGuestBytes64(StorePage1Ptr, StorePage1Len);
      CachedH2 = (StorePage2Len > 0U)
          ? ColdFrontendReuseCache::HashGuestBytes64(StorePage2Ptr, StorePage2Len) : 0ULL;
      HaveGuestHashes = true;
      Slots_[Target].P1PoolIdx = AcquireGuestBlob(StorePage1Ptr, StorePage1Len, CachedH1);
      Slots_[Target].P2PoolIdx = (StorePage2Len > 0U)
          ? AcquireGuestBlob(StorePage2Ptr, StorePage2Len, CachedH2) : kInvalidSlotIdx;
      std::memcpy(Dst.Snapshot.CompactStorage.get(), InMemLZCompScratch_.get(), PreCompLen);
      auto& S = Dst.Snapshot;
      S.Data.reset(); S.DataCapacity = 0U;
      S.ListData.reset(); S.ListCapacity = 0U;
      S.GuestBytesSize = StorePage1Len;
      S.Page2BytesSize = StorePage2Len;
      S.CompactUsedBytes = PreCompLen;
      S.DataOffset = 0U;
      S.ListOffset = 0U;
      S.DataSize = IRView.GetDataSize();
      S.ListSize = IRView.GetListSize();
      S.WasPostRA = WasPostRA;
      S.DecodedInstructions = Meta.DecodedInstructions;
      S.DecodedBytes = Meta.DecodedBytes;
      S.ExactExceptionBoundaryPC = Meta.ExactExceptionBoundaryPC;
      S.PageAuthFlags = Meta.PageAuthFlags;
      S.HasTrailingPartialInsn = Meta.HasTrailingPartialInsn;
      S.CodePageEpoch = Meta.CodePageEpoch;
      S.SessionId = Meta.SessionId;
      S.VerifiedSnapshotReads = Meta.VerifiedSnapshotReads;
      S.VerifiedMarkerCount = Meta.VerifiedMarkerCount;
      S.MultiblockClosed = Meta.MultiblockClosed;
      S.ProducerMaxInstructions = Meta.ProducerMaxInstructions;
      S.CallSiteInsns = Meta.CallSiteInsns;
      S.CallSiteBytes = Meta.CallSiteBytes;
      S.CallSiteTarget = Meta.CallSiteTarget;
      S.SnapshotMarkerFlags = Meta.SnapshotMarkerFlags;
      Slots_[Target].InMemLZBytes = static_cast<uint32_t>(PreCompLen);
      CaptureOk = true;
    }
  } else {
    CaptureOk = CapturedIRListSnapshot::CaptureIRListViewCompactWithPage2Into(
        IRView, Meta, StorePage1Ptr, StorePage1Len,
        StorePage2Ptr, StorePage2Len, Dst.Snapshot);
  }
  if (!CaptureOk) {
    if (ReplacingExisting) {
      ClearAndRecycle(Target, OldEntryPC);
    } else {
      ClearAndRecycleNoRebuild(Target);
      RebuildFilters();
    }
    ++SessionStats_.ProducerRejects;
    return false;
  }
  TotalStorageBytes_ += Dst.Snapshot.CompactUsedBytes;
  ChkIR__("after_capture", Target, ReplacingExisting, Evicted);
  Slots_[Target].Page1SpanSliced = Page1SpanSliced;
  Slots_[Target].Page2SpanSliced = Page2SpanSliced;
  Slots_[Target].Page1SpanOffset = static_cast<uint32_t>(StorePage1Off);
  Slots_[Target].Page2SpanOffset = static_cast<uint32_t>(StorePage2Off);

  const bool PageShapeChanged = ReplacingExisting &&
      (Dst.Key.RegionCodeSize != Key.RegionCodeSize ||
       Dst.Key.HasPage2 != Key.HasPage2 ||
       Dst.Key.Page2Base != Key.Page2Base ||
       Dst.Key.Page2Size != Key.Page2Size);
  Dst.Key.GuestArch = Key.GuestArch;
  Dst.Key.EntryPC = Key.EntryPC;
  Dst.Key.BasePC = Key.BasePC;
  Dst.Key.RegionCodeSize = Key.RegionCodeSize;
  Dst.Key.DecodedBytes = Key.DecodedBytes;
  Dst.Key.HasPage2 = Key.HasPage2;
  Dst.Key.Page2Base = Key.Page2Base;
  Dst.Key.Page2Size = Key.Page2Size;
  Dst.Key.GuestBytes.clear();
  Dst.Key.MaxInstructions = Key.MaxInstructions;
  Dst.Key.SnapshotLimitDowngradedFrom = Key.SnapshotLimitDowngradedFrom;
  Dst.Key.BudgetContextSafe = Key.BudgetContextSafe;
  Dst.Key.BudgetMemoryPages = Key.BudgetMemoryPages;
  Dst.Key.Compat32 = Key.Compat32;
  Dst.Key.EnableMultiblock = Key.EnableMultiblock;
  Dst.Key.MultiblockClosed = Key.MultiblockClosed;
  Dst.Key.EnableTailChaining = Key.EnableTailChaining;
  Dst.Key.HoistFastMemHelpers = Key.HoistFastMemHelpers;
  Dst.Key.ElideStraightlineBudgetCheck = Key.ElideStraightlineBudgetCheck;
  Dst.Key.InlineExternalTLB = Key.InlineExternalTLB;
  Dst.Key.ReadOnlyMemory = Key.ReadOnlyMemory;
  Dst.Key.TrapFlagOrSingleStep = Key.TrapFlagOrSingleStep;
  Dst.Key.AddressMode = Key.AddressMode;
  Dst.Key.DispatchMode = Key.DispatchMode;
  Dst.Key.RegionKind = Key.RegionKind;
  Dst.Key.CodePageEpoch = Key.CodePageEpoch;
  Dst.Key.PageAuthFlags = Key.PageAuthFlags;
  Dst.Key.SessionId = Key.SessionId;
  if (ReplacingExisting && (Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE)) {
    if (Slots_[Target].PCRebindable) {
      ContentIndexErase(Target, Slots_[Target].ContentHash);
    }
    if (Slots_[Target].EntryByteLen > 0U) {
      const uint8_t OldT = Slots_[Target].PrefixTier;
      if (OldT >= 1U) {
        Prefix4IndexErase(Target, Slots_[Target].Prefix4Hash);
      } else if (ShortRebindableCount_ > 0U) {
        --ShortRebindableCount_;
      }
      if (TierCounts_[OldT] > 0U) {
        --TierCounts_[OldT];
        if (TierCounts_[OldT] == 0U) {
          ActiveLenClasses_ &= static_cast<uint8_t>(~(1U << OldT));
        }
      }
      if (Slots_[Target].Data.Key.HasPage2 && !Slots_[Target].Data.Key.Compat32 && HasPage2Count_ > 0U) {
        --HasPage2Count_;
      }
    }
    Slots_[Target].PCRebindable = false;
    Slots_[Target].PCRebindablePIE = false;
    Slots_[Target].ContentHash = 0ULL;
    Slots_[Target].Prefix4Hash = 0ULL;
    Slots_[Target].RawPrefixHash = 0ULL;
    Slots_[Target].Prefix4Bytes = 0U;
    Slots_[Target].EntryByteLen = 0U;
    Slots_[Target].PrefixTier = 0U;
    Slots_[Target].FirstByte = 0U;
  }
  Slots_[Target].BytesHash = HaveGuestHashes
      ? CachedH1 : ColdFrontendReuseCache::HashGuestBytes64(StorePage1Ptr, StorePage1Len);
  Slots_[Target].Page2BytesHash = (StorePage2Len > 0U)
      ? (HaveGuestHashes ? CachedH2
                         : ColdFrontendReuseCache::HashGuestBytes64(StorePage2Ptr, StorePage2Len))
      : 0ULL;
  Slots_[Target].InsertSeq = NextInsertSeq_++;
  Slots_[Target].RawPrefixHash = 0ULL;
  Dst.Snapshot.ProvenRebindPolicyMask = CapturedIRListSnapshot::kRebindMaskNone;
  Dst.Snapshot.ProvenRebindSourcePC = 0ULL;
  const bool InSpanInlinedOk =
      (Dst.Snapshot.CallSiteInsns != 0U) &&
      IsCallSiteFullyInVerifiedSpan(Dst.Key, Dst.Snapshot,
                                    Slots_[Target].Page1SpanOffset,
                                    Slots_[Target].Page2SpanOffset);
  ChkIR__("before_mask", Target, ReplacingExisting, Evicted);
  if (EnableDiffPCIndex_ && !Key.Compat32 && !Dst.Snapshot.HasTrailingPartialInsn &&
      (Dst.Snapshot.CallSiteInsns == 0U || InSpanInlinedOk)) {
    // Use live IRView directly (skips RestoreIRListView() on cold Store!).
    const uint8_t Mask = CapturedIRListSnapshot::ComputeRebindPolicyMaskFromView(
        IRView, Key.EntryPC, Key.RegionKind == FrontendRegionKind::MultiBlockJIT, Key.HasPage2,
        EnablePieSyscallRebind_);
    Dst.Snapshot.ProvenRebindPolicyMask = InSpanInlinedOk
        ? CapturedIRListSnapshot::kRebindMaskNone : Mask;
    if (!InSpanInlinedOk && Mask != CapturedIRListSnapshot::kRebindMaskNone) {
      Dst.Snapshot.ProvenRebindSourcePC = Key.EntryPC;
    }
    const bool StrictOk = !InSpanInlinedOk &&
        ((Mask & CapturedIRListSnapshot::kRebindMaskStrict) != 0U);
    const bool PieOk = Mask != CapturedIRListSnapshot::kRebindMaskNone;
    if (StrictOk && !Key.HasPage2) {
      Slots_[Target].PCRebindable = true;
      Slots_[Target].ContentHash = ComputeContentKeyHash(
          Dst.Key, Slots_[Target].BytesHash, static_cast<uint32_t>(StorePage1Len));
    }
    if (PieOk) {
      Slots_[Target].PCRebindablePIE = true;
      const uint64_t StoredStart = Key.BasePC + StorePage1Off;
      if (Key.EntryPC >= StoredStart && (Key.EntryPC - StoredStart) < StorePage1Len) {
        const size_t EntryRel = static_cast<size_t>(Key.EntryPC - StoredStart);
        const size_t Avail = StorePage1Len - EntryRel;
        const uint8_t* EPtr = StorePage1Ptr + EntryRel;
        const uint8_t Tier = ComputePrefixTier(Avail);
        Slots_[Target].FirstByte = EPtr[0];
        Slots_[Target].PrefixTier = Tier;
        Slots_[Target].EntryByteLen = static_cast<uint8_t>((Avail >= 16U) ? 16U : Avail);
        if (Tier >= 1U) {
          const uint64_t PHash = HashPrefixBytes64(EPtr, TierPrefixLen(Tier));
          Slots_[Target].RawPrefixHash = PHash;
          Slots_[Target].Prefix4Bytes = PackPrefix4(EPtr, 4U);
          Slots_[Target].Prefix4Hash = ComputeTierPrefixModeHash(Tier, PHash, Dst.Key);
        }
      }
    }
  }

  Dst.MetaView.DecodedInstructions = Dst.Snapshot.DecodedInstructions;
  Dst.MetaView.DecodedBytes = Dst.Snapshot.DecodedBytes;
  Dst.MetaView.ExactExceptionBoundaryPC = Dst.Snapshot.ExactExceptionBoundaryPC;
  Dst.MetaView.PageAuthFlags = Dst.Snapshot.PageAuthFlags;
  Dst.MetaView.HasTrailingPartialInsn = Dst.Snapshot.HasTrailingPartialInsn;
  Dst.MetaView.WasPostRA = Dst.Snapshot.WasPostRA;
  Dst.MetaView.MultiblockClosed = Dst.Snapshot.MultiblockClosed;
  Dst.MetaView.ProducerMaxInstructions = Dst.Snapshot.ProducerMaxInstructions;
  Dst.MetaView.Payload.clear();

  if (!ReplacingExisting) {
    IndexInsert(Target);
  } else {
    if (Slots_[Target].PCRebindable) {
      ContentIndexInsert(Target);
    }
    if ((Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE) &&
        Slots_[Target].EntryByteLen > 0U) {
      const uint8_t Tier = Slots_[Target].PrefixTier;
      if (Tier >= 1U) {
        Prefix4IndexInsert(Target);
        Bloom16KSet(Prefix4Bloom_, Slots_[Target].Prefix4Hash);
        if (Tier == 3U) {
          Bloom16KSet(RawPrefix16Bloom_, Slots_[Target].RawPrefixHash);
        } else {
          const uint32_t RBit = RawTierBloomBitFromHash(Slots_[Target].RawPrefixHash);
          if (Tier == 2U) { RawPrefix8Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
          else { RawPrefix4Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
        }
      } else {
        const uint8_t B = Slots_[Target].FirstByte;
        ShortFirstByteMask_[B >> 6] |= (1ULL << (B & 63U));
        ++ShortRebindableCount_;
      }
      ++TierCounts_[Tier];
      ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
      if (Slots_[Target].Data.Key.HasPage2 && !Slots_[Target].Data.Key.Compat32) {
        ++HasPage2Count_;
        Page2ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
        if (Tier >= 1U) {
          const uint32_t P2B = Page2Prefix4Bit(Slots_[Target].Prefix4Bytes);
          Page2Prefix4Bloom_[P2B >> 6] |= (1ULL << (P2B & 63U));
        }
      }
    }
  }
  ChkIR__("after_insert", Target, ReplacingExisting, Evicted);
  if (Evicted) {
    SetPcBloomBit(Key.EntryPC);
    SetPageBloomForKey(Dst.Key);
    if (PageShapeChanged) {
      RebuildFilters();
    }
    const size_t RefreshThresh = std::max<size_t>(MaxEntries_ / 2U, 64U);
    if (EvictsSinceBloomRefresh_ >= RefreshThresh) {
      RefreshAllBlooms();
    }
  } else if (PageShapeChanged) {
    RebuildFilters();
  } else if (!ReplacingExisting) {
    SetPcBloomBit(Key.EntryPC);
    SetPageBloomForKey(Dst.Key);
  }
  ChkIR__("after_bloom", Target, ReplacingExisting, Evicted);
  ++SessionStats_.ProducerStores;
  if (IsExactStore) {
    ++SessionStats_.ExactRepeatableStores;
  } else {
    LastDeclinedSlotIdx_ = Target;
  }
  return true;
}

bool ColdProbeFallbackReuseSession::RecordDeclinedColdProbeView(
    const ColdFrontendReuseKeyView& Key,
    const FEXCore::IR::IRListView& IRView,
    const ColdFrontendSnapshotMeta& Meta) {
  if (MaxEntries_ == 0U ||
      Key.RegionKind != FrontendRegionKind::SingleBlockColdProbe ||
      Key.EnableMultiblock) {
    ++SessionStats_.ProducerRejects;
    return false;
  }
  // Reject ineligible non-BudgetProof probes on cheap scalar flags FIRST
  // (~3 instructions, ZERO IR walks, ZERO hashes, ZERO copies, ZERO evictions).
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
  return RecordExactFrontendViewImpl(Key, IRView, Meta, false);
}

bool ColdProbeFallbackReuseSession::TryConsumeImpl(
    const ColdFrontendReuseKeyView& QueryKey,
    bool AllowCommonFrontend,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  if (!MayContainEntryPC(QueryKey.EntryPC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerMisses;
    return false;
  }
  if (!ColdFrontendReuseCache::IsKeyViewWellFormed(QueryKey)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  uint32_t Idx = kInvalidSlotIdx;
  // O(1) immediate producer->consumer handoff fast path (Z2 W513 sync).
  if (LastDeclinedSlotIdx_ != kInvalidSlotIdx &&
      LastDeclinedSlotIdx_ < Slots_.size() &&
      Slots_[LastDeclinedSlotIdx_].Active) {
    const uint32_t Cand = LastDeclinedSlotIdx_;
    const auto& CD = Slots_[Cand].Data;
    if (!CD.Key.HasPage2 && CD.Snapshot.Page2BytesSize == 0U &&
        QueryKey.Page2BytesSize == 0U &&
        CD.Key.EntryPC == QueryKey.EntryPC &&
        CD.Key.SessionId == QueryKey.SessionId) {
      const uint8_t* StoredBytes = CD.Snapshot.HasCompactStorage() ? CD.Snapshot.CompactBase()
                                                                   : CD.Key.GuestBytes.data();
      const size_t StoredLen = CD.Snapshot.HasCompactStorage() ? CD.Snapshot.GuestBytesSize
                                                               : CD.Key.GuestBytes.size();
      if (ColdFrontendReuseCache::ValidateMatchViewWithBytes(
              CD.Key, StoredBytes, StoredLen, QueryKey, AllowCommonFrontend,
              &CD.MetaView, Slots_[Cand].BytesHash, 0ULL,
              Slots_[Cand].Page1SpanSliced, Slots_[Cand].Page1SpanOffset,
              Slots_[Cand].Page2SpanSliced) == ReuseRejectReason::None) {
        Idx = Cand;
        OutReason = ReuseRejectReason::None;
        LastDeclinedSlotIdx_ = kInvalidSlotIdx;
        ++SessionStats_.ImmediateHandoffHits;
      }
    }
  }
  if (Idx == kInvalidSlotIdx) {
    Idx = FindBestCandidate(QueryKey, OutReason, AllowCommonFrontend);
  }
  if (Idx == kInvalidSlotIdx) {
    RecordReject(OutReason);
    if (OutReason == ReuseRejectReason::CacheMiss) {
      ++SessionStats_.ConsumerMisses;
    } else {
      ++SessionStats_.ConsumerRejects;
    }
    return false;
  }
  auto& D = Slots_[Idx].Data;
  const uint64_t OldPC = D.Key.EntryPC;
  if (!D.Snapshot.IsValid()) {
    ClearAndRecycle(Idx, OldPC);
    OutReason = ReuseRejectReason::BytesMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return false;
  }
  const auto& S = D.Snapshot;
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
  OutMeta.CallSiteInsns = S.CallSiteInsns;
  OutMeta.CallSiteBytes = S.CallSiteBytes;
  OutMeta.CallSiteTarget = S.CallSiteTarget;
  OutMeta.SnapshotMarkerFlags = S.SnapshotMarkerFlags;

  // Subtract slot bytes BEFORE swapping OutSnapshot so caller's recycled
  // OutSnapshot.CompactUsedBytes can never corrupt TotalStorageBytes_.
  TotalStorageBytes_ = (TotalStorageBytes_ >= D.Snapshot.CompactUsedBytes)
      ? (TotalStorageBytes_ - D.Snapshot.CompactUsedBytes) : 0U;
  D.Snapshot.CompactUsedBytes = 0U;
  if (Slots_[Idx].InMemLZBytes > 0U) {
    const uint8_t* SrcD = nullptr;
    const uint8_t* SrcL = nullptr;
    if (!DecompressSlotIRToScratch(Slots_[Idx], SrcD, SrcL) ||
        !EnsureAlignedCapacity(OutSnapshot.Data, OutSnapshot.DataCapacity, S.DataSize) ||
        !EnsureAlignedCapacity(OutSnapshot.ListData, OutSnapshot.ListCapacity, S.ListSize)) {
      ClearAndRecycle(Idx, OldPC);
      OutReason = ReuseRejectReason::CacheMiss;
      ++SessionStats_.ConsumerRejects;
      return false;
    }
    std::memcpy(OutSnapshot.Data.get(), SrcD, S.DataSize);
    std::memcpy(OutSnapshot.ListData.get(), SrcL, S.ListSize);
    OutSnapshot.CompactStorage.reset();
    OutSnapshot.CompactCapacity = 0U;
    OutSnapshot.CompactUsedBytes = 0U;
    OutSnapshot.GuestBytesSize = 0U;
    OutSnapshot.Page2BytesSize = 0U;
    OutSnapshot.DataOffset = 0U;
    OutSnapshot.ListOffset = 0U;
    OutSnapshot.DataSize = S.DataSize;
    OutSnapshot.ListSize = S.ListSize;
    OutSnapshot.WasPostRA = S.WasPostRA;
    OutSnapshot.DecodedInstructions = S.DecodedInstructions;
    OutSnapshot.DecodedBytes = S.DecodedBytes;
    OutSnapshot.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    OutSnapshot.PageAuthFlags = S.PageAuthFlags;
    OutSnapshot.HasTrailingPartialInsn = S.HasTrailingPartialInsn;
    OutSnapshot.CodePageEpoch = S.CodePageEpoch;
    OutSnapshot.SessionId = S.SessionId;
    OutSnapshot.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
    OutSnapshot.VerifiedMarkerCount = S.VerifiedMarkerCount;
    OutSnapshot.MultiblockClosed = S.MultiblockClosed;
    OutSnapshot.ProducerMaxInstructions = S.ProducerMaxInstructions;
    OutSnapshot.CallSiteInsns = S.CallSiteInsns;
    OutSnapshot.CallSiteBytes = S.CallSiteBytes;
    OutSnapshot.CallSiteTarget = S.CallSiteTarget;
    OutSnapshot.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
    OutSnapshot.ProvenRebindPolicyMask = S.ProvenRebindPolicyMask;
    OutSnapshot.ProvenRebindSourcePC = S.ProvenRebindSourcePC;
  } else {
    // Swap caller's OutSnapshot with the slot so repeated consumers recycle
    // aligned Data/ListData buffers with zero malloc/free churn.
    std::swap(OutSnapshot, D.Snapshot);
    D.Snapshot.CompactUsedBytes = 0U;
  }
  ClearAndRecycle(Idx, OldPC);

  OutReason = ReuseRejectReason::None;
  ++CacheStats_.Hits;
  ++SessionStats_.ConsumerHits;
  return true;
}

bool ColdProbeFallbackReuseSession::LookupAndTakeView(
    const ColdFrontendReuseKeyView& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason,
    bool AllowCommonFrontend) {
  return TryConsumeImpl(QueryKey, AllowCommonFrontend, OutSnapshot, OutMeta, OutReason);
}

bool ColdProbeFallbackReuseSession::TryConsumeCommonFrontendForJitFallbackView(
    const ColdFrontendReuseKeyView& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  return TryConsumeImpl(QueryKey, true, OutSnapshot, OutMeta, OutReason);
}

bool ColdProbeFallbackReuseSession::TryConsumeForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  return TryConsumeImpl(MakeKeyView(QueryKey), false, OutSnapshot, OutMeta, OutReason);
}

bool ColdProbeFallbackReuseSession::TryConsumeCommonFrontendForJitFallback(
    const ColdFrontendReuseKey& QueryKey,
    CapturedIRListSnapshot& OutSnapshot,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  return TryConsumeImpl(MakeKeyView(QueryKey), true, OutSnapshot, OutMeta, OutReason);
}

const CapturedIRListSnapshot* ColdProbeFallbackReuseSession::LookupReusableSnapshotView(
    const ColdFrontendReuseKeyView& QueryKey,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason,
    bool AllowCommonFrontend) noexcept {
  if (!MayContainEntryPC(QueryKey.EntryPC)) {
    OutReason = ReuseRejectReason::CacheMiss;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerMisses;
    return nullptr;
  }
  if (!ColdFrontendReuseCache::IsKeyViewWellFormed(QueryKey)) {
    OutReason = ReuseRejectReason::BoundaryMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return nullptr;
  }
  uint32_t Idx = kInvalidSlotIdx;
  // O(1) immediate producer->consumer handoff fast path (Z2 W513 sync).
  if (LastDeclinedSlotIdx_ != kInvalidSlotIdx &&
      LastDeclinedSlotIdx_ < Slots_.size() &&
      Slots_[LastDeclinedSlotIdx_].Active) {
    const uint32_t Cand = LastDeclinedSlotIdx_;
    const auto& CD = Slots_[Cand].Data;
    if (!CD.Key.HasPage2 && CD.Snapshot.Page2BytesSize == 0U &&
        QueryKey.Page2BytesSize == 0U &&
        CD.Key.EntryPC == QueryKey.EntryPC &&
        CD.Key.SessionId == QueryKey.SessionId) {
      const uint8_t* StoredBytes = CD.Snapshot.HasCompactStorage() ? CD.Snapshot.CompactBase()
                                                                   : CD.Key.GuestBytes.data();
      const size_t StoredLen = CD.Snapshot.HasCompactStorage() ? CD.Snapshot.GuestBytesSize
                                                               : CD.Key.GuestBytes.size();
      if (ColdFrontendReuseCache::ValidateMatchViewWithBytes(
              CD.Key, StoredBytes, StoredLen, QueryKey, AllowCommonFrontend,
              &CD.MetaView, Slots_[Cand].BytesHash, 0ULL,
              Slots_[Cand].Page1SpanSliced, Slots_[Cand].Page1SpanOffset,
              Slots_[Cand].Page2SpanSliced) == ReuseRejectReason::None) {
        Idx = Cand;
        OutReason = ReuseRejectReason::None;
        LastDeclinedSlotIdx_ = kInvalidSlotIdx;
        ++SessionStats_.ImmediateHandoffHits;
      }
    }
  }
  if (Idx == kInvalidSlotIdx) {
    Idx = FindBestCandidate(QueryKey, OutReason, AllowCommonFrontend);
  }
  if (Idx == kInvalidSlotIdx) {
    RecordReject(OutReason);
    if (OutReason == ReuseRejectReason::CacheMiss) {
      ++SessionStats_.ConsumerMisses;
    } else {
      ++SessionStats_.ConsumerRejects;
    }
    return nullptr;
  }
  auto& D = Slots_[Idx].Data;
  const auto& S = D.Snapshot;
  const bool IsLZ = (Slots_[Idx].InMemLZBytes > 0U);
  const bool SlotOk = IsLZ
      ? (static_cast<bool>(S.CompactStorage) && S.DataSize > 0U && S.ListSize > 0U)
      : S.IsValid();
  if (!SlotOk) {
    ClearAndRecycle(Idx, D.Key.EntryPC);
    OutReason = ReuseRejectReason::BytesMismatch;
    RecordReject(OutReason);
    ++SessionStats_.ConsumerRejects;
    return nullptr;
  }
  const CapturedIRListSnapshot* RetSnap = &S;
  if (IsLZ) {
    const uint8_t* SrcD = nullptr;
    const uint8_t* SrcL = nullptr;
    bool HotHit = false;
    if (HotDecodedCap_ > 0U && Slots_[Idx].HotIdx != kInvalidSlotIdx &&
        Slots_[Idx].HotIdx < HotSlots_.size()) {
      const auto& HS = HotSlots_[Slots_[Idx].HotIdx];
      if (HS.OwnerSlotIdx == Idx &&
          HS.DataSize == S.DataSize && HS.ListSize == S.ListSize &&
          HS.Data && HS.ListData) {
        SrcD = HS.Data.get();
        SrcL = HS.ListData.get();
        HotMoveToFront(Slots_[Idx].HotIdx);
        ++HotHits_;
        HotHit = true;
      }
    }
    if (!HotHit) {
      if (!DecompressSlotIRToScratch(Slots_[Idx], SrcD, SrcL)) {
        ClearAndRecycle(Idx, D.Key.EntryPC);
        OutReason = ReuseRejectReason::CacheMiss;
        ++SessionStats_.ConsumerRejects;
        return nullptr;
      }
      if (HotDecodedCap_ > 0U) {
        ++HotMisses_;
        HotPromoteDecoded(Idx, Slots_[Idx], SrcD, S.DataSize, SrcL, S.ListSize);
      }
    }
    if (!EnsureAlignedCapacity(RepeatableLZScratch_.Data, RepeatableLZScratch_.DataCapacity, S.DataSize) ||
        !EnsureAlignedCapacity(RepeatableLZScratch_.ListData, RepeatableLZScratch_.ListCapacity, S.ListSize)) {
      OutReason = ReuseRejectReason::CacheMiss;
      ++SessionStats_.ConsumerRejects;
      return nullptr;
    }
    std::memcpy(RepeatableLZScratch_.Data.get(), SrcD, S.DataSize);
    std::memcpy(RepeatableLZScratch_.ListData.get(), SrcL, S.ListSize);
    RepeatableLZScratch_.CompactStorage.reset();
    RepeatableLZScratch_.CompactCapacity = 0U;
    RepeatableLZScratch_.CompactUsedBytes = 0U;
    RepeatableLZScratch_.GuestBytesSize = 0U;
    RepeatableLZScratch_.Page2BytesSize = 0U;
    RepeatableLZScratch_.DataOffset = 0U;
    RepeatableLZScratch_.ListOffset = 0U;
    RepeatableLZScratch_.DataSize = S.DataSize;
    RepeatableLZScratch_.ListSize = S.ListSize;
    RepeatableLZScratch_.WasPostRA = S.WasPostRA;
    RepeatableLZScratch_.DecodedInstructions = S.DecodedInstructions;
    RepeatableLZScratch_.DecodedBytes = S.DecodedBytes;
    RepeatableLZScratch_.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    RepeatableLZScratch_.PageAuthFlags = S.PageAuthFlags;
    RepeatableLZScratch_.HasTrailingPartialInsn = S.HasTrailingPartialInsn;
    RepeatableLZScratch_.CodePageEpoch = S.CodePageEpoch;
    RepeatableLZScratch_.SessionId = S.SessionId;
    RepeatableLZScratch_.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
    RepeatableLZScratch_.VerifiedMarkerCount = S.VerifiedMarkerCount;
    RepeatableLZScratch_.MultiblockClosed = S.MultiblockClosed;
    RepeatableLZScratch_.ProducerMaxInstructions = S.ProducerMaxInstructions;
    RepeatableLZScratch_.CallSiteInsns = S.CallSiteInsns;
    RepeatableLZScratch_.CallSiteBytes = S.CallSiteBytes;
    RepeatableLZScratch_.CallSiteTarget = S.CallSiteTarget;
    RepeatableLZScratch_.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
    RepeatableLZScratch_.ProvenRebindPolicyMask = S.ProvenRebindPolicyMask;
    RepeatableLZScratch_.ProvenRebindSourcePC = S.ProvenRebindSourcePC;
    RetSnap = &RepeatableLZScratch_;
  }
  if (Slots_[Idx].ReuseToken < kMaxReuseToken) {
    ++Slots_[Idx].ReuseToken;
  }
  MoveToFront(Idx);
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
  OutMeta.CallSiteInsns = S.CallSiteInsns;
  OutMeta.CallSiteBytes = S.CallSiteBytes;
  OutMeta.CallSiteTarget = S.CallSiteTarget;
  OutMeta.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
  OutReason = ReuseRejectReason::None;
  ++CacheStats_.Hits;
  ++SessionStats_.ConsumerHits;
  return RetSnap;
}

bool ColdProbeFallbackReuseSession::TryReuseCommonFrontendRepeatableView(
    const ColdFrontendReuseKeyView& QueryKey,
    std::optional<FEXCore::IR::IRListView>& OutView,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  const CapturedIRListSnapshot* Snap = LookupReusableSnapshotView(QueryKey, OutMeta, OutReason, true);
  if (!Snap) {
    OutView.reset();
    return false;
  }
  OutView.emplace(Snap->RestoreIRListView());
  ++SessionStats_.CommonFrontendRepeatableHits;
  return true;
}

bool ColdProbeFallbackReuseSession::TryReuseExactRepeatableView(
    const ColdFrontendReuseKeyView& QueryKey,
    std::optional<FEXCore::IR::IRListView>& OutView,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason) {
  const CapturedIRListSnapshot* Snap = LookupReusableSnapshotView(QueryKey, OutMeta, OutReason, false);
  if (!Snap) {
    OutView.reset();
    return false;
  }
  OutView.emplace(Snap->RestoreIRListView());
  ++SessionStats_.ExactRepeatableHits;
  return true;
}

bool ColdProbeFallbackReuseSession::TryReuseByContentDifferentPCView(
    const ColdFrontendReuseKeyView& QueryKey,
    CapturedIRListSnapshot& OutRebound,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason,
    const FrontendPCRebindPolicy* PolicyPtr) {
  const FrontendPCRebindPolicy EffPolicy =
      PolicyPtr ? *PolicyPtr : FrontendPCRebindPolicy{false, false, false};
  OutReason = ReuseRejectReason::CacheMiss;
  if (ActiveCount_ == 0U || QueryKey.Compat32 || QueryKey.HasPage2 ||
      QueryKey.GuestBytesPtr == nullptr || QueryKey.GuestBytesSize == 0U ||
      static_cast<uint64_t>(QueryKey.GuestBytesSize) != QueryKey.RegionCodeSize ||
      QueryKey.EntryPC < QueryKey.BasePC ||
      QueryKey.EntryPC - QueryKey.BasePC >= QueryKey.GuestBytesSize) {
    ++SessionStats_.DiffPCMisses;
    return false;
  }

  const uint64_t QEntryOff = QueryKey.EntryPC - QueryKey.BasePC;
  const uint64_t BytesToPageEnd = 4096ULL - (QueryKey.EntryPC & 4095ULL);
  const bool NeedStrict = !EffPolicy.AllowRipRelativeData &&
                          !EffPolicy.AllowExact64Call &&
                          !EffPolicy.AllowSyscall;

  auto TryMatchSlot = [&](uint32_t Idx, bool KnownSpan) -> bool {
    const auto& N = Slots_[Idx];
    if (!N.Active || N.Data.Key.Compat32 || N.Data.Key.HasPage2) {
      return false;
    }
    if (NeedStrict ? !N.PCRebindable : !(N.PCRebindable || N.PCRebindablePIE)) {
      return false;
    }
    if (!EffPolicy.AllowSyscall &&
        N.Data.Snapshot.ProvenRebindPolicyMask ==
            CapturedIRListSnapshot::kRebindMaskPieExact64Syscall) {
      return false;
    }
    if (!SameRebindModeAndBudget(N.Data.Key, QueryKey)) {
      return false;
    }
    // Defense-in-depth (Z2 W537 / Z3 W463): reject multi-instruction downgraded
    // stubs (e.g., Limit=Position-1 endbr64;push rbp;mov rbp,rsp) when queried
    // with SnapshotLimitDowngradedFrom==0, while preserving legitimate 1-insn
    // downgraded matches (e.g., ind_call_rip_got).
    if (N.Data.Key.SnapshotLimitDowngradedFrom != 0U &&
        QueryKey.SnapshotLimitDowngradedFrom == 0U &&
        !(N.Data.Key.MaxInstructions == 1U && N.Data.Snapshot.DecodedInstructions == 1U)) {
      return false;
    }
    if (N.Data.Snapshot.CallSiteInsns != 0U &&
      !(EffPolicy.AllowInSpanInlinedCall && EffPolicy.AllowExact64Call &&
        EffPolicy.AllowRipRelativeData &&
        IsCallSiteFullyInVerifiedSpan(N.Data.Key, N.Data.Snapshot,
                                      N.Page1SpanOffset, N.Page2SpanOffset))) {
    return false;
  }
  const size_t StoredP1Len = N.Data.Snapshot.GuestBytesSize;
    const uint8_t* StoredP1Ptr = SlotP1Ptr(N);
    if (!StoredP1Ptr || StoredP1Len == 0U) {
      return false;
    }
    const uint64_t StoredStart = N.Data.Key.BasePC + N.Page1SpanOffset;
    if (N.Data.Key.EntryPC < StoredStart) {
      return false;
    }
    const uint64_t StoredPre = N.Data.Key.EntryPC - StoredStart;
    if (StoredPre > StoredP1Len) {
      return false;
    }
    const size_t StoredPost = StoredP1Len - static_cast<size_t>(StoredPre);
    // Strict 4 KiB page-boundary crossing guard: a single-page (!HasPage2)
    // snapshot MUST NEVER be rebound onto an entry PC where its decoded bytes
    // would cross a 4 KiB page boundary (could alter NeedBranchPage,
    // PARTIAL_DECODE_INST, or Page2 permissions).
    if (StoredPost > BytesToPageEnd) {
      ++SessionStats_.DiffPCPageCrossRejects;
      ++SessionStats_.DiffPCRejects;
      return false;
    }
    if (QEntryOff < StoredPre ||
        (QueryKey.GuestBytesSize - static_cast<size_t>(QEntryOff)) < StoredPost) {
      return false;
    }
    const size_t QStart = static_cast<size_t>(QEntryOff - StoredPre);
    if (KnownSpan) {
      const size_t QSpanOff = static_cast<size_t>(QueryKey.ProvenPage1Offset);
      const size_t QSpanLen = static_cast<size_t>(QueryKey.ProvenPage1SpanBytes);
      if (QSpanOff != QStart || QSpanLen != StoredP1Len) {
        return false;
      }
    }
    if (std::memcmp(QueryKey.GuestBytesPtr + QStart, StoredP1Ptr, StoredP1Len) != 0) {
      return false;
    }
    CapturedIRListSnapshot Rebound;
    if (!TryRebindFrontendIRToPCWithPolicy(N.Data.Snapshot, N.Data.Key.EntryPC,
                                           QueryKey.EntryPC, EffPolicy, Rebound, nullptr)) {
      ++SessionStats_.DiffPCRejects;
      return false;
    }
    OutMeta.DecodedInstructions = Rebound.DecodedInstructions;
    OutMeta.DecodedBytes = Rebound.DecodedBytes;
    OutMeta.ExactExceptionBoundaryPC = Rebound.ExactExceptionBoundaryPC;
    OutMeta.PageAuthFlags = Rebound.PageAuthFlags;
    OutMeta.HasTrailingPartialInsn = Rebound.HasTrailingPartialInsn;
    OutMeta.CodePageEpoch = Rebound.CodePageEpoch;
    OutMeta.SessionId = Rebound.SessionId;
    OutMeta.VerifiedSnapshotReads = Rebound.VerifiedSnapshotReads;
    OutMeta.VerifiedMarkerCount = Rebound.VerifiedMarkerCount;
    OutMeta.MultiblockClosed = Rebound.MultiblockClosed;
    OutMeta.ProducerMaxInstructions = Rebound.ProducerMaxInstructions;
    OutMeta.CallSiteInsns = Rebound.CallSiteInsns;
    OutMeta.CallSiteBytes = Rebound.CallSiteBytes;
    OutMeta.CallSiteTarget = Rebound.CallSiteTarget;
    OutMeta.SnapshotMarkerFlags = Rebound.SnapshotMarkerFlags;
    OutRebound = std::move(Rebound);
    if (Slots_[Idx].ReuseToken < kMaxReuseToken) {
      ++Slots_[Idx].ReuseToken;
    }
    MoveToFront(Idx);
    ++SessionStats_.DiffPCHits;
    OutReason = ReuseRejectReason::None;
    return true;
  };

  if (NeedStrict && QueryKey.ProvenPage1SpanBytes > 0U && !ContentIndex_.empty()) {
    const size_t QOff = static_cast<size_t>(QueryKey.ProvenPage1Offset);
    const size_t QLen = static_cast<size_t>(QueryKey.ProvenPage1SpanBytes);
    if (QOff > QueryKey.GuestBytesSize || QLen > QueryKey.GuestBytesSize - QOff) {
      ++SessionStats_.DiffPCMisses;
      return false;
    }
    const uint64_t QBytesHash = ColdFrontendReuseCache::HashGuestBytes64(
        QueryKey.GuestBytesPtr + QOff, QLen);
    const uint64_t QContentHash = ComputeContentKeyHashView(
        QueryKey, QBytesHash, static_cast<uint32_t>(QLen));
    const size_t Mask = ContentIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(QContentHash)) & Mask;
         ContentIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = ContentIndex_[Pos];
      if (Slots_[Idx].ContentHash == QContentHash && TryMatchSlot(Idx, true)) {
        return true;
      }
    }
    ++SessionStats_.DiffPCMisses;
    return false;
  }

  // Blind or PIE-policy lookup delegates to the O(1) prefix-indexed path.
  if (QueryKey.ProvenPage1SpanBytes == 0U) {
    return TryReuseByContentBlindDifferentPCView(
        QueryKey, OutRebound, OutMeta, OutReason, PolicyPtr);
  }
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    if (TryMatchSlot(Idx, true)) {
      return true;
    }
  }
  ++SessionStats_.DiffPCMisses;
  return false;
}

bool ColdProbeFallbackReuseSession::TryReuseByContentBlindDifferentPCView(
    const ColdFrontendReuseKeyView& QueryKey,
    CapturedIRListSnapshot& OutRebound,
    ColdFrontendSnapshotMeta& OutMeta,
    ReuseRejectReason& OutReason,
    const FrontendPCRebindPolicy* PolicyPtr) {
  const bool DoAudit = EnableRebindAudit_;
  const auto TLook0 = DoAudit ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point {};
  if (DoAudit) {
    LastRebindAudit_ = {};
  }
  const FrontendPCRebindPolicy EffPolicy =
      PolicyPtr ? *PolicyPtr : FrontendPCRebindPolicy{false, false, false};
  OutReason = ReuseRejectReason::CacheMiss;
  if (ActiveCount_ == 0U || QueryKey.Compat32 ||
      QueryKey.GuestBytesPtr == nullptr || QueryKey.GuestBytesSize == 0U ||
      static_cast<uint64_t>(QueryKey.GuestBytesSize) != QueryKey.RegionCodeSize ||
      QueryKey.EntryPC < QueryKey.BasePC ||
      QueryKey.EntryPC - QueryKey.BasePC >= QueryKey.GuestBytesSize) {
    ++SessionStats_.DiffPCBlindPrefixMisses;
    ++SessionStats_.DiffPCMisses;
    return false;
  }
  const uint64_t QEntryOff = QueryKey.EntryPC - QueryKey.BasePC;
  const uint64_t BytesToPageEnd = 4096ULL - (QueryKey.EntryPC & 4095ULL);
  const size_t Avail = QueryKey.GuestBytesSize - static_cast<size_t>(QEntryOff);
  const uint8_t* EPtr = QueryKey.GuestBytesPtr + QEntryOff;
  // Note (Z3 W488): skip redundant MayContainContentPrefix4() pre-check here;
  // the Tier 3->2->1->0 loop right below executes the exact same RawPrefix*Bloom_
  // and ShortFirstByteMask_ checks once without double-hashing EPtr on every hit.
  const bool NeedStrict = !EffPolicy.AllowRipRelativeData &&
                          !EffPolicy.AllowExact64Call &&
                          !EffPolicy.AllowSyscall;

  auto TryCandidate = [&](uint32_t Idx) -> bool {
    const auto& N = Slots_[Idx];
    if (!N.Active || N.Data.Key.Compat32 || N.Data.Key.HasPage2 != QueryKey.HasPage2) {
      return false;
    }
    if (NeedStrict ? (!N.PCRebindable || N.Data.Key.HasPage2)
                   : !(N.PCRebindable || N.PCRebindablePIE)) {
      return false;
    }
    if (!EffPolicy.AllowSyscall &&
        N.Data.Snapshot.ProvenRebindPolicyMask ==
            CapturedIRListSnapshot::kRebindMaskPieExact64Syscall) {
      return false;
    }
    if (!SameRebindModeAndBudget(N.Data.Key, QueryKey)) {
      return false;
    }
    // Defense-in-depth (Z2 W537 / Z3 W463): reject multi-instruction downgraded
    // stubs (e.g., Limit=Position-1 endbr64;push rbp;mov rbp,rsp) when queried
    // with SnapshotLimitDowngradedFrom==0, while preserving legitimate 1-insn
    // downgraded matches (e.g., ind_call_rip_got).
    if (N.Data.Key.SnapshotLimitDowngradedFrom != 0U &&
        QueryKey.SnapshotLimitDowngradedFrom == 0U &&
        !(N.Data.Key.MaxInstructions == 1U && N.Data.Snapshot.DecodedInstructions == 1U)) {
      return false;
    }
    if (N.Data.Snapshot.CallSiteInsns != 0U &&
      !(EffPolicy.AllowInSpanInlinedCall && EffPolicy.AllowExact64Call &&
        EffPolicy.AllowRipRelativeData &&
        IsCallSiteFullyInVerifiedSpan(N.Data.Key, N.Data.Snapshot,
                                      N.Page1SpanOffset, N.Page2SpanOffset))) {
    return false;
  }
  const size_t StoredP1Len = N.Data.Snapshot.GuestBytesSize;
    const uint8_t* StoredP1Ptr = SlotP1Ptr(N);
    if (!StoredP1Ptr || StoredP1Len == 0U) {
      return false;
    }
    const uint64_t StoredStart = N.Data.Key.BasePC + N.Page1SpanOffset;
    if (N.Data.Key.EntryPC < StoredStart) {
      return false;
    }
    const uint64_t StoredPre = N.Data.Key.EntryPC - StoredStart;
    if (StoredPre > StoredP1Len) {
      return false;
    }
    const size_t StoredPost = StoredP1Len - static_cast<size_t>(StoredPre);
    if (!N.Data.Key.HasPage2) {
      // Strict 4 KiB page-boundary crossing guard for single-page entries.
      if (StoredPost > BytesToPageEnd) {
        ++SessionStats_.DiffPCPageCrossRejects;
        ++SessionStats_.DiffPCRejects;
        return false;
      }
    } else {
      // 2-page ASLR crossing entry: require IDENTICAL page-crossing offset,
      // identical relative Page2 delta, valid readable Page2, and exact bytes!
      if ((QueryKey.EntryPC & 4095ULL) != (N.Data.Key.EntryPC & 4095ULL)) {
        ++SessionStats_.DiffPCPageCrossRejects;
        ++SessionStats_.DiffPCRejects;
        return false;
      }
      if (!QueryKey.HasPage2 || QueryKey.Page2BytesPtr == nullptr ||
          QueryKey.Page2BytesSize == 0U ||
          static_cast<uint64_t>(QueryKey.Page2BytesSize) != QueryKey.Page2Size) {
        ++SessionStats_.DiffPCPageCrossRejects;
        ++SessionStats_.DiffPCRejects;
        return false;
      }
      if ((QueryKey.Page2Base - QueryKey.BasePC) !=
          (N.Data.Key.Page2Base - N.Data.Key.BasePC)) {
        ++SessionStats_.DiffPCPageCrossRejects;
        ++SessionStats_.DiffPCRejects;
        return false;
      }
      const size_t StoredP2Len = N.Data.Snapshot.Page2BytesSize;
      const uint8_t* StoredP2Ptr = SlotP2Ptr(N);
      if (StoredP2Len > 0U) {
        const size_t P2Off = static_cast<size_t>(N.Page2SpanOffset);
        if (!StoredP2Ptr || P2Off > QueryKey.Page2BytesSize ||
            StoredP2Len > QueryKey.Page2BytesSize - P2Off ||
            std::memcmp(QueryKey.Page2BytesPtr + P2Off, StoredP2Ptr, StoredP2Len) != 0) {
          ++SessionStats_.DiffPCRejects;
          return false;
        }
      }
    }
    if (QEntryOff < StoredPre || Avail < StoredPost) {
      return false;
    }
    const size_t QStart = static_cast<size_t>(QEntryOff - StoredPre);
    if (std::memcmp(QueryKey.GuestBytesPtr + QStart, StoredP1Ptr, StoredP1Len) != 0) {
      return false;
    }
    std::chrono::steady_clock::time_point TRebEnd {};
    if (DoAudit) {
      TRebEnd = std::chrono::steady_clock::now();
      LastRebindAudit_.LookupMs =
          std::chrono::duration_cast<std::chrono::nanoseconds>(TRebEnd - TLook0).count() / 1e6;
    }
    if (!RebindSlotToPCInto(Idx, N, QueryKey.EntryPC, EffPolicy, OutRebound,
                            DoAudit ? &LastRebindAudit_ : nullptr)) {
      ++SessionStats_.DiffPCRejects;
      return false;
    }
    const auto TPost0 = DoAudit ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point {};
    OutMeta.DecodedInstructions = OutRebound.DecodedInstructions;
    OutMeta.DecodedBytes = OutRebound.DecodedBytes;
    OutMeta.ExactExceptionBoundaryPC = OutRebound.ExactExceptionBoundaryPC;
    OutMeta.PageAuthFlags = OutRebound.PageAuthFlags;
    OutMeta.HasTrailingPartialInsn = OutRebound.HasTrailingPartialInsn;
    OutMeta.CodePageEpoch = OutRebound.CodePageEpoch;
    OutMeta.SessionId = OutRebound.SessionId;
    OutMeta.VerifiedSnapshotReads = OutRebound.VerifiedSnapshotReads;
    OutMeta.VerifiedMarkerCount = OutRebound.VerifiedMarkerCount;
    OutMeta.MultiblockClosed = OutRebound.MultiblockClosed;
    OutMeta.ProducerMaxInstructions = OutRebound.ProducerMaxInstructions;
    OutMeta.CallSiteInsns = OutRebound.CallSiteInsns;
    OutMeta.CallSiteBytes = OutRebound.CallSiteBytes;
    OutMeta.CallSiteTarget = OutRebound.CallSiteTarget;
    OutMeta.SnapshotMarkerFlags = OutRebound.SnapshotMarkerFlags;
    OutMeta.VerifiedPage2Offset = N.Data.Key.HasPage2 ? N.Page2SpanOffset : 0U;
    OutMeta.VerifiedPage2SpanBytes =
        N.Data.Key.HasPage2 ? static_cast<uint32_t>(N.Data.Snapshot.Page2BytesSize) : 0U;
    if (Slots_[Idx].ReuseToken < kMaxReuseToken) {
      ++Slots_[Idx].ReuseToken;
    }
    MoveToFront(Idx);
    ++SessionStats_.DiffPCHits;
    OutReason = ReuseRejectReason::None;
    if (DoAudit) {
      LastRebindAudit_.FinalizeMs +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - TPost0)
              .count() /
          1e6;
    }
    return true;
  };

  // Tier 3 (16B) -> Tier 2 (8B) -> Tier 1 (4B) via unified Prefix4Index_ gated
  // by ActiveLenClasses_ and per-tier RawPrefix*Bloom_ + mode-mixed Prefix4Bloom_.
  if (!Prefix4Index_.empty()) {
    const size_t Mask = Prefix4Index_.size() - 1U;
    for (uint8_t Tier = 3U; Tier >= 1U; --Tier) {
      if ((ActiveLenClasses_ & (1U << Tier)) == 0U) {
        continue;
      }
      const size_t PLen = TierPrefixLen(Tier);
      if (Avail < PLen) {
        continue;
      }
      const uint64_t RawH = HashPrefixBytes64(EPtr, PLen);
      bool RawHit = false;
      if (Tier == 3U) {
        RawHit = Bloom16KTest(RawPrefix16Bloom_, RawH);
      } else {
        const uint32_t RBit = RawTierBloomBitFromHash(RawH);
        RawHit = (Tier == 2U)
                     ? (((RawPrefix8Bloom_[RBit >> 6] >> (RBit & 63U)) & 1ULL) != 0ULL)
                     : (((RawPrefix4Bloom_[RBit >> 6] >> (RBit & 63U)) & 1ULL) != 0ULL);
      }
      if (!RawHit) {
        continue;
      }
      const uint64_t THash = ComputeTierPrefixModeHashView(Tier, RawH, QueryKey);
      if (!Bloom16KTest(Prefix4Bloom_, THash)) {
        continue;
      }
      const uint32_t WantTag = PackPrefixTag(Tier, THash);
      for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(THash)) & Mask;
           Prefix4Index_[Pos].SlotIdx != kInvalidSlotIdx;
           Pos = (Pos + 1U) & Mask) {
        const PrefixBucket B = Prefix4Index_[Pos];
        ++SessionStats_.DiffPCProbes;
        if (B.Tag == WantTag &&
            Slots_[B.SlotIdx].Prefix4Hash == THash &&
            TryCandidate(B.SlotIdx)) {
          return true;
        }
      }
    }
  }

  // Tier 0: 256-bit first-byte filter for rare 1..3-byte entries (e.g. `ret`, `leave; ret`).
  if ((ActiveLenClasses_ & 1U) != 0U && ShortRebindableCount_ > 0U && Avail > 0U) {
    const uint8_t B0 = EPtr[0];
    if (((ShortFirstByteMask_[B0 >> 6] >> (B0 & 63U)) & 1ULL) != 0ULL) {
      for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
        if (Slots_[Idx].PrefixTier == 0U && Slots_[Idx].EntryByteLen > 0U &&
            Slots_[Idx].FirstByte == B0) {
          ++SessionStats_.DiffPCProbes;
          if (TryCandidate(Idx)) {
            return true;
          }
        }
      }
    }
  }

  ++SessionStats_.DiffPCBlindPrefixMisses;
  ++SessionStats_.DiffPCMisses;
  return false;
}

bool ColdProbeFallbackReuseSession::PeekRequiredBranchPagePC(
    const ColdFrontendReuseKeyView& QueryKey,
    uint64_t& OutPage2BasePC,
    const FrontendPCRebindPolicy* PolicyPtr) const noexcept {
  OutPage2BasePC = 0ULL;
  if (HasPage2Count_ == 0U || ActiveCount_ == 0U || QueryKey.Compat32 || QueryKey.HasPage2 ||
      QueryKey.GuestBytesPtr == nullptr || QueryKey.GuestBytesSize == 0U ||
      static_cast<uint64_t>(QueryKey.GuestBytesSize) != QueryKey.RegionCodeSize ||
      QueryKey.EntryPC < QueryKey.BasePC ||
      QueryKey.EntryPC - QueryKey.BasePC >= QueryKey.GuestBytesSize) {
    return false;
  }
  if (PolicyPtr != nullptr &&
      !PolicyPtr->AllowRipRelativeData &&
      !PolicyPtr->AllowExact64Call &&
      !PolicyPtr->AllowSyscall) {
    return false;
  }
  const uint64_t QEntryOff = QueryKey.EntryPC - QueryKey.BasePC;
  const size_t Avail = QueryKey.GuestBytesSize - static_cast<size_t>(QEntryOff);
  const uint8_t* EPtr = QueryKey.GuestBytesPtr + QEntryOff;
  // Z3 W466 ultra-fast 1-bit L1 bloom reject for non-HasPage2 functions!
  const uint32_t QP4 = (Avail >= 4U) ? PackPrefix4(EPtr, 4U) : 0U;
  if (Avail >= 4U) {
    const uint32_t P2Bit = Page2Prefix4Bit(QP4);
    if (((Page2Prefix4Bloom_[P2Bit >> 6] >> (P2Bit & 63U)) & 1ULL) == 0ULL &&
        (Page2ActiveLenClasses_ & 1U) == 0U) {
      return false;
    }
  } else if ((Page2ActiveLenClasses_ & 1U) == 0U) {
    return false;
  }

  // Probe using HasPage2=true mode mix so Bloom/Prefix4Index_ locate HasPage2 entries.
  ColdFrontendReuseKeyView P2Probe = QueryKey;
  P2Probe.HasPage2 = true;
  const uint64_t QEntryPageOff = QueryKey.EntryPC & 4095ULL;

  auto MatchesPeekCandidate = [&](uint32_t Idx, uint64_t& OutCandP2, size_t& OutP1Len) -> bool {
    const auto& N = Slots_[Idx];
    if (!N.Active || !N.Data.Key.HasPage2 || N.Data.Key.Compat32) {
      return false;
    }
    if (QEntryPageOff != (N.Data.Key.EntryPC & 4095ULL)) {
      return false;
    }
    if (N.PrefixTier >= 1U && Avail >= 4U && N.Prefix4Bytes != QP4) {
      return false;
    }
    if (!(N.PCRebindable || N.PCRebindablePIE)) {
      return false;
    }
    if (!SameRebindModeAndBudget(N.Data.Key, P2Probe)) {
      return false;
    }
    // Same P0 SnapshotLimitDowngradedFrom defense-in-depth guard as TryCandidate (Z2 W537 / Z3 W463).
    if (N.Data.Key.SnapshotLimitDowngradedFrom != 0U &&
        P2Probe.SnapshotLimitDowngradedFrom == 0U &&
        !(N.Data.Key.MaxInstructions == 1U && N.Data.Snapshot.DecodedInstructions == 1U)) {
      return false;
    }
    if (N.Data.Snapshot.CallSiteInsns != 0U &&
      !(PolicyPtr != nullptr && PolicyPtr->AllowInSpanInlinedCall &&
        PolicyPtr->AllowExact64Call && PolicyPtr->AllowRipRelativeData &&
        IsCallSiteFullyInVerifiedSpan(N.Data.Key, N.Data.Snapshot,
                                      N.Page1SpanOffset, N.Page2SpanOffset))) {
    return false;
  }
  const size_t StoredP1Len = N.Data.Snapshot.GuestBytesSize;
    const uint8_t* StoredP1Ptr = SlotP1Ptr(N);
    if (!StoredP1Ptr || StoredP1Len == 0U) {
      return false;
    }
    const uint64_t StoredStart = N.Data.Key.BasePC + N.Page1SpanOffset;
    if (N.Data.Key.EntryPC < StoredStart) {
      return false;
    }
    const uint64_t StoredPre = N.Data.Key.EntryPC - StoredStart;
    if (StoredPre > StoredP1Len) {
      return false;
    }
    const size_t StoredPost = StoredP1Len - static_cast<size_t>(StoredPre);
    if (QEntryOff < StoredPre || Avail < StoredPost) {
      return false;
    }
    const size_t QStart = static_cast<size_t>(QEntryOff - StoredPre);
    if (std::memcmp(QueryKey.GuestBytesPtr + QStart, StoredP1Ptr, StoredP1Len) != 0) {
      return false;
    }
    uint64_t CandP2 = 0ULL;
    if (N.Data.Key.Page2Base >= N.Data.Key.BasePC) {
      const uint64_t Fwd = N.Data.Key.Page2Base - N.Data.Key.BasePC;
      if (Fwd == 0ULL || Fwd > std::numeric_limits<uint64_t>::max() - QueryKey.BasePC) {
        return false;
      }
      CandP2 = QueryKey.BasePC + Fwd;
    } else {
      const uint64_t Back = N.Data.Key.BasePC - N.Data.Key.Page2Base;
      if (Back == 0ULL || Back > QueryKey.BasePC) {
        return false;
      }
      CandP2 = QueryKey.BasePC - Back;
    }
    if (CandP2 == 0ULL || CandP2 == QueryKey.BasePC) {
      return false;
    }
    OutCandP2 = CandP2;
    OutP1Len = StoredP1Len;
    return true;
  };

  // Z3 W465 conflict hardening: strictly prefer the longest exact full P1Span
  // match (never let a shorter prefix collision mask a longer exact match),
  // and fail-closed (return false) if two distinct Page2Deltas tie on the exact
  // same longest P1Span.
  bool Found = false;
  bool AmbiguousTie = false;
  size_t BestP1Len = 0U;
  uint64_t BestP2 = 0ULL;
  auto RecordCand = [&](uint64_t CandP2, size_t P1Len) noexcept {
    if (!Found || P1Len > BestP1Len) {
      Found = true;
      BestP1Len = P1Len;
      BestP2 = CandP2;
      AmbiguousTie = false;
    } else if (P1Len == BestP1Len && CandP2 != BestP2) {
      AmbiguousTie = true;
    }
  };

  if (!Prefix4Index_.empty()) {
    const size_t Mask = Prefix4Index_.size() - 1U;
    for (uint8_t Tier = 3U; Tier >= 1U; --Tier) {
      if ((Page2ActiveLenClasses_ & (1U << Tier)) == 0U) {
        continue;
      }
      const size_t PLen = TierPrefixLen(Tier);
      if (Avail < PLen) {
        continue;
      }
      const uint64_t RawH = HashPrefixBytes64(EPtr, PLen);
      bool RawHit = false;
      if (Tier == 3U) {
        RawHit = Bloom16KTest(RawPrefix16Bloom_, RawH);
      } else {
        const uint32_t RBit = RawTierBloomBitFromHash(RawH);
        RawHit = (Tier == 2U)
                     ? (((RawPrefix8Bloom_[RBit >> 6] >> (RBit & 63U)) & 1ULL) != 0ULL)
                     : (((RawPrefix4Bloom_[RBit >> 6] >> (RBit & 63U)) & 1ULL) != 0ULL);
      }
      if (!RawHit) {
        continue;
      }
      const uint64_t THash = ComputeTierPrefixModeHashView(Tier, RawH, P2Probe);
      if (!Bloom16KTest(Prefix4Bloom_, THash)) {
        continue;
      }
      const uint32_t WantTag = PackPrefixTag(Tier, THash);
      for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(THash)) & Mask;
           Prefix4Index_[Pos].SlotIdx != kInvalidSlotIdx;
           Pos = (Pos + 1U) & Mask) {
        const PrefixBucket B = Prefix4Index_[Pos];
        uint64_t CandP2 = 0ULL;
        size_t P1Len = 0U;
        if (B.Tag == WantTag &&
            Slots_[B.SlotIdx].Prefix4Hash == THash &&
            MatchesPeekCandidate(B.SlotIdx, CandP2, P1Len)) {
          RecordCand(CandP2, P1Len);
        }
      }
      if (Found) {
        if (AmbiguousTie) {
          return false;
        }
        OutPage2BasePC = BestP2;
        return true;
      }
    }
  }

  if ((Page2ActiveLenClasses_ & 1U) != 0U && ShortRebindableCount_ > 0U && Avail > 0U) {
    const uint8_t B0 = EPtr[0];
    if (((ShortFirstByteMask_[B0 >> 6] >> (B0 & 63U)) & 1ULL) != 0ULL) {
      for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
        uint64_t CandP2 = 0ULL;
        size_t P1Len = 0U;
        if (Slots_[Idx].PrefixTier == 0U && Slots_[Idx].EntryByteLen > 0U &&
            Slots_[Idx].FirstByte == B0 &&
            MatchesPeekCandidate(Idx, CandP2, P1Len)) {
          RecordCand(CandP2, P1Len);
        }
      }
      if (Found && !AmbiguousTie) {
        OutPage2BasePC = BestP2;
        return true;
      }
    }
  }

  return false;
}

size_t ColdProbeFallbackReuseSession::InvalidateAll() noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    ClearAndRecycleNoRebuild(Idx);
    ++Removed;
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPC(uint64_t PC) noexcept {
  if (!HasEntryOnPage(PC)) {
    return 0; // O(1) page-bloom fast exit.
  }
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    const auto& K = Slots_[Idx].Data.Key;
    const bool Match =
        (K.EntryPC == PC) ||
        ColdFrontendReuseCache::PointInRange(PC, K.BasePC, K.RegionCodeSize) ||
        (K.HasPage2 && ColdFrontendReuseCache::PointInRange(PC, K.Page2Base, K.Page2Size));
    if (Match) {
      ClearAndRecycleNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateByPageRange(uint64_t Base, uint64_t Size) noexcept {
  if (Size == 0ULL || !PageRangeMayHit(Base, Size)) {
    return 0; // O(1) page-bloom fast exit.
  }
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    const auto& K = Slots_[Idx].Data.Key;
    const bool Match =
        ColdFrontendReuseCache::PointInRange(K.EntryPC, Base, Size) ||
        ColdFrontendReuseCache::RangesOverlap(K.BasePC, K.RegionCodeSize, Base, Size) ||
        (K.HasPage2 && ColdFrontendReuseCache::RangesOverlap(K.Page2Base, K.Page2Size, Base, Size));
    if (Match) {
      ClearAndRecycleNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateBeforeEpoch(uint64_t MinEpoch) noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    if (Slots_[Idx].Data.Key.CodePageEpoch < MinEpoch) {
      ClearAndRecycleNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

size_t ColdProbeFallbackReuseSession::InvalidateSession(uint64_t SessionId) noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    if (Slots_[Idx].Data.Key.SessionId == SessionId) {
      ClearAndRecycleNoRebuild(Idx);
      ++Removed;
    }
    Idx = Next;
  }
  if (Removed > 0U) {
    RebuildIndex();
    RebuildFilters();
  }
  LastDeclinedSlotIdx_ = kInvalidSlotIdx;
  CacheStats_.Invalidations += Removed;
  SessionStats_.Invalidations += Removed;
  return Removed;
}

namespace {

struct PortableBatchHeader {
  uint32_t Magic {0};
  uint32_t Version {0};
  uint32_t EntryCount {0};
  uint32_t Flags {0};
  uint64_t TotalBytes {0};
  uint64_t Checksum64 {0};
};
static_assert(sizeof(PortableBatchHeader) == 32U);

constexpr uint32_t kPEFlagHasPage2 = 1U << 0;
constexpr uint32_t kPEFlagBudgetContextSafe = 1U << 1;
constexpr uint32_t kPEFlagCompat32 = 1U << 2;
constexpr uint32_t kPEFlagEnableMultiblock = 1U << 3;
constexpr uint32_t kPEFlagMultiblockClosed = 1U << 4;
constexpr uint32_t kPEFlagEnableTailChaining = 1U << 5;
constexpr uint32_t kPEFlagHoistFastMemHelpers = 1U << 6;
constexpr uint32_t kPEFlagElideStraightlineBudgetCheck = 1U << 7;
constexpr uint32_t kPEFlagInlineExternalTLB = 1U << 8;
constexpr uint32_t kPEFlagReadOnlyMemory = 1U << 9;
constexpr uint32_t kPEFlagTrapFlagOrSingleStep = 1U << 10;
constexpr uint32_t kPEFlagWasPostRA = 1U << 11;
constexpr uint32_t kPEFlagHasTrailingPartialInsn = 1U << 12;
constexpr uint32_t kPEFlagPage1SpanSliced = 1U << 13;
constexpr uint32_t kPEFlagPage2SpanSliced = 1U << 14;
constexpr uint32_t kPEFlagDowngraded = 1U << 15;
constexpr uint32_t kPEFlagAllValid = (1U << 16) - 1U;

struct PortableEntryHeader {
  uint32_t EntryMagic {0};
  uint32_t Flags {0};
  uint8_t GuestArch {0};
  uint8_t AddressMode {0};
  uint8_t DispatchMode {0};
  uint8_t RegionKind {0};
  uint32_t MaxInstructions {0};
  uint64_t EntryPC {0};
  uint64_t BasePC {0};
  uint32_t RegionCodeSize {0};
  uint32_t DecodedBytes {0};
  uint64_t Page2Base {0};
  uint32_t Page2Size {0};
  uint32_t Page1SpanOffset {0};
  uint32_t Page1SpanBytes {0};
  uint32_t Page2SpanOffset {0};
  uint32_t Page2SpanBytes {0};
  uint32_t Reserved {0};
  uint64_t BudgetMemoryPages {0};
  uint64_t CodePageEpoch {0};
  uint64_t PageAuthFlags {0};
  uint64_t SessionId {0};
  uint32_t DecodedInstructions {0};
  uint32_t VerifiedSnapshotReads {0};
  uint32_t VerifiedMarkerCount {0};
  uint32_t ProducerMaxInstructions {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint32_t CallSiteInsns {0};
  uint32_t CallSiteBytes {0};
  uint64_t CallSiteTarget {0};
  uint32_t SnapshotMarkerFlags {0};
  uint32_t DataSize {0};
  uint32_t ListSize {0};
  uint32_t Reserved2 {0};
  uint64_t BytesHash {0};
  uint64_t Page2BytesHash {0};
};
static_assert(sizeof(PortableEntryHeader) == 176U);

struct ValidatedPortableEntry {
  PortableEntryHeader Hdr {};
  const uint8_t* P1Ptr {nullptr};
  const uint8_t* P2Ptr {nullptr};
  const uint8_t* DataPtr {nullptr};
  const uint8_t* ListPtr {nullptr};
  size_t NeedBytes {0};
};

} // namespace

bool ColdProbeFallbackReuseSession::ExportBatch(std::vector<uint8_t>& OutBlob) const {
  return ExportBatchSince(0ULL, OutBlob, nullptr);
}

bool ColdProbeFallbackReuseSession::ExportBatchSince(uint64_t SinceSeq,
                                                     std::vector<uint8_t>& OutBlob,
                                                     uint64_t* OutMaxSeq) const {
  OutBlob.clear();
  if (OutMaxSeq) {
    *OutMaxSeq = SinceSeq;
  }
  if (ActiveCount_ > kMaxPortableBatchEntries) {
    return false;
  }
  // Compute exact total payload size first (zero allocs when OutBlob capacity suffices).
  size_t PayloadSize = 0U;
  uint32_t EntryCount = 0U;
  uint64_t MaxSeq = SinceSeq;
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    const auto& S = N.Data.Snapshot;
    if (!N.Active || N.InsertSeq <= SinceSeq) {
      continue;
    }
    const bool SlotOk = (N.InMemLZBytes == 0U)
        ? (S.IsValid() && S.HasCompactStorage())
        : (S.CompactStorage && S.DataSize > 0U && S.ListSize > 0U);
    if (!SlotOk) {
      return false;
    }
    const size_t EntryBytes =
        sizeof(PortableEntryHeader) + S.GuestBytesSize + S.Page2BytesSize + S.DataSize + S.ListSize;
    if (S.GuestBytesSize > std::numeric_limits<uint32_t>::max() ||
        S.Page2BytesSize > std::numeric_limits<uint32_t>::max() ||
        S.DataSize > std::numeric_limits<uint32_t>::max() ||
        S.ListSize > std::numeric_limits<uint32_t>::max() ||
        EntryBytes > std::numeric_limits<size_t>::max() - PayloadSize) {
      return false;
    }
    PayloadSize += EntryBytes;
    if (N.InsertSeq > MaxSeq) {
      MaxSeq = N.InsertSeq;
    }
    ++EntryCount;
  }

  OutBlob.resize(sizeof(PortableBatchHeader) + PayloadSize);
  size_t Off = sizeof(PortableBatchHeader);
  // Export LRU -> MRU so sequential import naturally restores MRU -> LRU order.
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    if (!N.Active || N.InsertSeq <= SinceSeq) {
      continue;
    }
    const auto& K = N.Data.Key;
    const auto& S = N.Data.Snapshot;
    PortableEntryHeader EH {};
    EH.EntryMagic = kPortableEntryMagic;
    EH.Flags = (K.HasPage2 ? kPEFlagHasPage2 : 0U) |
               (K.BudgetContextSafe ? kPEFlagBudgetContextSafe : 0U) |
               (K.Compat32 ? kPEFlagCompat32 : 0U) |
               (K.EnableMultiblock ? kPEFlagEnableMultiblock : 0U) |
               (K.MultiblockClosed ? kPEFlagMultiblockClosed : 0U) |
               (K.EnableTailChaining ? kPEFlagEnableTailChaining : 0U) |
               (K.HoistFastMemHelpers ? kPEFlagHoistFastMemHelpers : 0U) |
               (K.ElideStraightlineBudgetCheck ? kPEFlagElideStraightlineBudgetCheck : 0U) |
               (K.InlineExternalTLB ? kPEFlagInlineExternalTLB : 0U) |
               (K.ReadOnlyMemory ? kPEFlagReadOnlyMemory : 0U) |
               (K.TrapFlagOrSingleStep ? kPEFlagTrapFlagOrSingleStep : 0U) |
               (S.WasPostRA ? kPEFlagWasPostRA : 0U) |
               (S.HasTrailingPartialInsn ? kPEFlagHasTrailingPartialInsn : 0U) |
               (N.Page1SpanSliced ? kPEFlagPage1SpanSliced : 0U) |
               (N.Page2SpanSliced ? kPEFlagPage2SpanSliced : 0U);
    EH.GuestArch = K.GuestArch;
    EH.AddressMode = K.AddressMode;
    EH.DispatchMode = K.DispatchMode;
    EH.RegionKind = static_cast<uint8_t>(K.RegionKind);
    EH.MaxInstructions = K.MaxInstructions;
    EH.EntryPC = K.EntryPC;
    EH.BasePC = K.BasePC;
    EH.RegionCodeSize = K.RegionCodeSize;
    EH.DecodedBytes = K.DecodedBytes;
    EH.Page2Base = K.Page2Base;
    EH.Page2Size = K.Page2Size;
    EH.Page1SpanOffset = N.Page1SpanOffset;
    EH.Page1SpanBytes = static_cast<uint32_t>(S.GuestBytesSize);
    EH.Page2SpanOffset = N.Page2SpanOffset;
    EH.Page2SpanBytes = static_cast<uint32_t>(S.Page2BytesSize);
    EH.BudgetMemoryPages = K.BudgetMemoryPages;
    EH.CodePageEpoch = K.CodePageEpoch;
    EH.PageAuthFlags = K.PageAuthFlags;
    EH.SessionId = K.SessionId;
    EH.DecodedInstructions = S.DecodedInstructions;
    EH.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
    EH.VerifiedMarkerCount = S.VerifiedMarkerCount;
    EH.ProducerMaxInstructions = S.ProducerMaxInstructions;
    EH.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    EH.CallSiteInsns = S.CallSiteInsns;
    EH.CallSiteBytes = S.CallSiteBytes;
    EH.CallSiteTarget = S.CallSiteTarget;
    EH.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
    EH.DataSize = static_cast<uint32_t>(S.DataSize);
    EH.ListSize = static_cast<uint32_t>(S.ListSize);
    if (K.SnapshotLimitDowngradedFrom != 0U) {
      EH.Flags |= kPEFlagDowngraded;
      EH.Reserved = K.SnapshotLimitDowngradedFrom;
    } else {
      EH.Reserved = 0U;
    }
    EH.BytesHash = N.BytesHash;
    EH.Page2BytesHash = N.Page2BytesHash;

    std::memcpy(OutBlob.data() + Off, &EH, sizeof(EH));
    Off += sizeof(EH);
    if (S.GuestBytesSize > 0U) {
      std::memcpy(OutBlob.data() + Off, SlotP1Ptr(N), S.GuestBytesSize);
      Off += S.GuestBytesSize;
    }
    if (S.Page2BytesSize > 0U) {
      std::memcpy(OutBlob.data() + Off, SlotP2Ptr(N), S.Page2BytesSize);
      Off += S.Page2BytesSize;
    }
    if (N.InMemLZBytes > 0U) {
      const uint8_t* SrcD = nullptr;
      const uint8_t* SrcL = nullptr;
      if (!DecompressSlotIRToScratch(N, SrcD, SrcL)) {
        return false;
      }
      std::memcpy(OutBlob.data() + Off, SrcD, S.DataSize);
      Off += S.DataSize;
      std::memcpy(OutBlob.data() + Off, SrcL, S.ListSize);
      Off += S.ListSize;
    } else {
      std::memcpy(OutBlob.data() + Off, S.DataPtr(), S.DataSize);
      Off += S.DataSize;
      std::memcpy(OutBlob.data() + Off, S.ListPtr(), S.ListSize);
      Off += S.ListSize;
    }
  }

  PortableBatchHeader BH {};
  BH.Magic = kPortableBatchMagic;
  BH.Version = kPortableBatchVersion;
  BH.EntryCount = EntryCount;
  BH.Flags = 0U;
  BH.TotalBytes = static_cast<uint64_t>(PayloadSize);
  BH.Checksum64 = ColdFrontendReuseCache::HashGuestBytes64(
      OutBlob.data() + sizeof(PortableBatchHeader), PayloadSize);
  std::memcpy(OutBlob.data(), &BH, sizeof(BH));
  if (OutMaxSeq) {
    *OutMaxSeq = MaxSeq;
  }
  return true;
}

namespace {
void CompressZeroSkip8(const uint8_t* Src, size_t SrcLen, std::vector<uint8_t>& OutPayload) {
  OutPayload.clear();
  OutPayload.reserve(sizeof(uint64_t) + ((SrcLen + 7U) / 8U) * 9U);
  OutPayload.resize(sizeof(uint64_t));
  const uint64_t RawLen64 = static_cast<uint64_t>(SrcLen);
  std::memcpy(OutPayload.data(), &RawLen64, sizeof(RawLen64));
  size_t Pos = 0U;
  while (Pos < SrcLen) {
    const size_t Group = (SrcLen - Pos < 8U) ? (SrcLen - Pos) : 8U;
    uint8_t Mask = 0U;
    uint8_t NonZero[8];
    size_t NzCount = 0U;
    for (size_t I = 0U; I < Group; ++I) {
      const uint8_t B = Src[Pos + I];
      if (B != 0U) {
        Mask |= static_cast<uint8_t>(1U << I);
        NonZero[NzCount++] = B;
      }
    }
    OutPayload.push_back(Mask);
    for (size_t I = 0U; I < NzCount; ++I) {
      OutPayload.push_back(NonZero[I]);
    }
    Pos += Group;
  }
}

void FlushLZLiteralsRaw(const uint8_t* Src, size_t Start, size_t End, uint8_t*& OutPtr) noexcept {
  size_t Cur = Start;
  while (Cur < End) {
    const size_t Chunk = (End - Cur > 128U) ? 128U : (End - Cur);
    *OutPtr++ = static_cast<uint8_t>(Chunk - 1U);
    std::memcpy(OutPtr, Src + Cur, Chunk);
    OutPtr += Chunk;
    Cur += Chunk;
  }
}

// Valid BlobPoolLZ literal-only emitter for ExportWireMode::RawFast (Z3 W481):
// skips LZ77 hash probing on export and match copying on import (zero wire/decoder changes).
size_t CompressLZ77LiteralOnly(const uint8_t* Src, size_t SrcLen, uint8_t* OutBuf) noexcept {
  const uint64_t RawLen64 = static_cast<uint64_t>(SrcLen);
  std::memcpy(OutBuf, &RawLen64, sizeof(RawLen64));
  uint8_t* OutPtr = OutBuf + sizeof(RawLen64);
  if (SrcLen > 0U) {
    FlushLZLiteralsRaw(Src, 0U, SrcLen, OutPtr);
  }
  return static_cast<size_t>(OutPtr - OutBuf);
}

// Fast MIT-clean 4-lane parallel 64-bit rotate-xor-multiply checksum with full
// avalanche finalizer (Z3 W482). Selected ONLY when kPortableFlagParallelHash4
// is set in PortableBatchHeader::Flags; legacy HashGuestBytes64 remains 100% intact.
uint64_t HashParallel4Bytes64(const uint8_t* Data, size_t Size) noexcept {
  constexpr uint64_t kSeed0 = 0x9e3779b97f4a7c15ULL;
  constexpr uint64_t kSeed1 = 0xbf58476d1ce4e5b9ULL;
  constexpr uint64_t kSeed2 = 0x94d049bb133111ebULL;
  constexpr uint64_t kSeed3 = 0x517cc1b727220a95ULL;
  constexpr uint64_t kMul0  = 0x9e3779b97f4a7c55ULL;
  constexpr uint64_t kMul1  = 0xff51afd7ed558ccdULL;
  constexpr uint64_t kMul2  = 0xc4ceb9fe1a85ec53ULL;
  constexpr uint64_t kMul3  = 0xd6e8feb86659fd93ULL;
  auto RotL = [](uint64_t X, unsigned S) noexcept -> uint64_t {
    return (X << S) | (X >> (64U - S));
  };

  uint64_t H0 = kSeed0 ^ static_cast<uint64_t>(Size);
  uint64_t H1 = kSeed1 + static_cast<uint64_t>(Size);
  uint64_t H2 = kSeed2 ^ (static_cast<uint64_t>(Size) * kMul0);
  uint64_t H3 = kSeed3 - static_cast<uint64_t>(Size);
  if (Data && Size > 0U) {
    const uint8_t* P = Data;
    size_t Rem = Size;
    while (Rem >= 32U) {
      uint64_t W0 = 0ULL, W1 = 0ULL, W2 = 0ULL, W3 = 0ULL;
      std::memcpy(&W0, P, 8U);
      std::memcpy(&W1, P + 8U, 8U);
      std::memcpy(&W2, P + 16U, 8U);
      std::memcpy(&W3, P + 24U, 8U);
      H0 = (RotL(H0, 23U) ^ W0) * kMul0;
      H1 = (RotL(H1, 29U) ^ W1) * kMul1;
      H2 = (RotL(H2, 31U) ^ W2) * kMul2;
      H3 = (RotL(H3, 37U) ^ W3) * kMul3;
      P += 32U;
      Rem -= 32U;
    }
    while (Rem >= 8U) {
      uint64_t W = 0ULL;
      std::memcpy(&W, P, 8U);
      H0 = (RotL(H0, 23U) ^ W) * kMul0;
      P += 8U;
      Rem -= 8U;
    }
    if (Rem > 0U) {
      uint64_t Tail = 0ULL;
      std::memcpy(&Tail, P, Rem);
      H1 = (RotL(H1, 29U) ^ (Tail + kSeed0)) * kMul1;
    }
  }
  uint64_t H = H0 ^ RotL(H1, 17U) ^ RotL(H2, 31U) ^ RotL(H3, 43U);
  H ^= H >> 33;
  H *= kMul1;
  H ^= H >> 33;
  H *= kMul2;
  H ^= H >> 33;
  return H;
}

// Streaming 100% bit-identical producer for HashParallel4Bytes64 (Z3 W494).
// Eliminates the second 10.9 MiB DRAM read pass in RawFast export!
struct ParallelHash4Streamer {
  static constexpr uint64_t kSeed0 = 0x9e3779b97f4a7c15ULL;
  static constexpr uint64_t kSeed1 = 0xbf58476d1ce4e5b9ULL;
  static constexpr uint64_t kSeed2 = 0x94d049bb133111ebULL;
  static constexpr uint64_t kSeed3 = 0x517cc1b727220a95ULL;
  static constexpr uint64_t kMul0  = 0x9e3779b97f4a7c55ULL;
  static constexpr uint64_t kMul1  = 0xff51afd7ed558ccdULL;
  static constexpr uint64_t kMul2  = 0xc4ceb9fe1a85ec53ULL;
  static constexpr uint64_t kMul3  = 0xd6e8feb86659fd93ULL;
  static constexpr uint64_t RotL(uint64_t X, unsigned S) noexcept {
    return (X << S) | (X >> (64U - S));
  }
  uint64_t H0 {0}, H1 {0}, H2 {0}, H3 {0};
  uint8_t Buf[32] {};
  size_t BufLen {0};

  explicit ParallelHash4Streamer(size_t TotalSize) noexcept
      : H0(kSeed0 ^ static_cast<uint64_t>(TotalSize)),
        H1(kSeed1 + static_cast<uint64_t>(TotalSize)),
        H2(kSeed2 ^ (static_cast<uint64_t>(TotalSize) * kMul0)),
        H3(kSeed3 - static_cast<uint64_t>(TotalSize)) {}

  void Step32(const uint8_t* P) noexcept {
    uint64_t W0 = 0ULL, W1 = 0ULL, W2 = 0ULL, W3 = 0ULL;
    std::memcpy(&W0, P, 8U);
    std::memcpy(&W1, P + 8U, 8U);
    std::memcpy(&W2, P + 16U, 8U);
    std::memcpy(&W3, P + 24U, 8U);
    H0 = (RotL(H0, 23U) ^ W0) * kMul0;
    H1 = (RotL(H1, 29U) ^ W1) * kMul1;
    H2 = (RotL(H2, 31U) ^ W2) * kMul2;
    H3 = (RotL(H3, 37U) ^ W3) * kMul3;
  }

  void UpdateOnly(const uint8_t* Src, size_t Len) noexcept {
    if (Len == 0U) {
      return;
    }
    size_t Off = 0U;
    if (BufLen > 0U) {
      const size_t Need = 32U - BufLen;
      const size_t Take = (Len < Need) ? Len : Need;
      std::memcpy(Buf + BufLen, Src, Take);
      BufLen += Take;
      Off += Take;
      if (BufLen == 32U) {
        Step32(Buf);
        BufLen = 0U;
      }
    }
    while (Off + 32U <= Len) {
      Step32(Src + Off);
      Off += 32U;
    }
    if (Off < Len) {
      std::memcpy(Buf, Src + Off, Len - Off);
      BufLen = Len - Off;
    }
  }

  void CopyAndUpdate(uint8_t* Dst, const uint8_t* Src, size_t Len) noexcept {
    if (Len == 0U) {
      return;
    }
    size_t Off = 0U;
    if (BufLen > 0U) {
      const size_t Need = 32U - BufLen;
      const size_t Take = (Len < Need) ? Len : Need;
      std::memcpy(Dst, Src, Take);
      std::memcpy(Buf + BufLen, Src, Take);
      BufLen += Take;
      Off += Take;
      if (BufLen == 32U) {
        Step32(Buf);
        BufLen = 0U;
      }
    }
    while (Off + 32U <= Len) {
      uint64_t W0 = 0ULL, W1 = 0ULL, W2 = 0ULL, W3 = 0ULL;
      std::memcpy(&W0, Src + Off, 8U);
      std::memcpy(&W1, Src + Off + 8U, 8U);
      std::memcpy(&W2, Src + Off + 16U, 8U);
      std::memcpy(&W3, Src + Off + 24U, 8U);
      std::memcpy(Dst + Off, &W0, 8U);
      std::memcpy(Dst + Off + 8U, &W1, 8U);
      std::memcpy(Dst + Off + 16U, &W2, 8U);
      std::memcpy(Dst + Off + 24U, &W3, 8U);
      H0 = (RotL(H0, 23U) ^ W0) * kMul0;
      H1 = (RotL(H1, 29U) ^ W1) * kMul1;
      H2 = (RotL(H2, 31U) ^ W2) * kMul2;
      H3 = (RotL(H3, 37U) ^ W3) * kMul3;
      Off += 32U;
    }
    if (Off < Len) {
      const size_t Rem = Len - Off;
      std::memcpy(Dst + Off, Src + Off, Rem);
      std::memcpy(Buf, Src + Off, Rem);
      BufLen = Rem;
    }
  }

  [[nodiscard]] uint64_t Finalize() noexcept {
    const uint8_t* P = Buf;
    size_t Rem = BufLen;
    while (Rem >= 8U) {
      uint64_t W = 0ULL;
      std::memcpy(&W, P, 8U);
      H0 = (RotL(H0, 23U) ^ W) * kMul0;
      P += 8U;
      Rem -= 8U;
    }
    if (Rem > 0U) {
      uint64_t Tail = 0ULL;
      std::memcpy(&Tail, P, Rem);
      H1 = (RotL(H1, 29U) ^ (Tail + kSeed0)) * kMul1;
    }
    uint64_t H = H0 ^ RotL(H1, 17U) ^ RotL(H2, 31U) ^ RotL(H3, 43U);
    H ^= H >> 33;
    H *= kMul1;
    H ^= H >> 33;
    H *= kMul2;
    H ^= H >> 33;
    return H;
  }
};

size_t CompressLZ77Raw(const uint8_t* Src, size_t SrcLen, uint8_t* OutBuf) noexcept {
  // Fast MIT-clean byte-oriented LZ77: 2-way 8K hash table with base-offset
  // generation stamping (eliminates 64 KiB memset per call — Z3 W458),
  // 65535B window, min_match=4, max_match=131, literals 1..128, ctzll.
  const uint64_t RawLen64 = static_cast<uint64_t>(SrcLen);
  std::memcpy(OutBuf, &RawLen64, sizeof(RawLen64));
  uint8_t* OutPtr = OutBuf + sizeof(RawLen64);
  if (SrcLen == 0U) {
    return sizeof(RawLen64);
  }
  constexpr uint32_t kHashSize = 8192U;
  thread_local uint32_t Table[kHashSize][2];
  thread_local uint32_t BaseOff = 0U;
  if (BaseOff == 0U || SrcLen >= 0x6F000000ULL || BaseOff > 0x6F000000U - static_cast<uint32_t>(SrcLen)) {
    std::memset(Table, 0, sizeof(Table));
    BaseOff = 1U;
  }
  const uint32_t CurBase = BaseOff;
  if (SrcLen < 0x6F000000ULL) {
    BaseOff += static_cast<uint32_t>(SrcLen) + 65536U;
  }
  auto MatchAt = [&](size_t Pos, uint32_t PrevStamped, uint32_t Cur4) noexcept -> size_t {
    if (PrevStamped < CurBase) {
      return 0U;
    }
    const size_t Prev = static_cast<size_t>(PrevStamped - CurBase);
    if (Pos <= Prev || (Pos - Prev) > 65535U) {
      return 0U;
    }
    uint32_t Prev4 = 0U;
    std::memcpy(&Prev4, Src + Prev, 4U);
    if (Prev4 != Cur4) {
      return 0U;
    }
    size_t MaxLen = SrcLen - Pos;
    if (MaxLen > 131U) { MaxLen = 131U; }
    size_t MatchLen = 4U;
    while (MatchLen + 8U <= MaxLen) {
      uint64_t A = 0ULL, B = 0ULL;
      std::memcpy(&A, Src + Prev + MatchLen, 8U);
      std::memcpy(&B, Src + Pos + MatchLen, 8U);
      const uint64_t Diff = A ^ B;
      if (Diff != 0ULL) {
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        return MatchLen + static_cast<size_t>(__builtin_ctzll(Diff) >> 3);
#else
        break;
#endif
      }
      MatchLen += 8U;
    }
    while (MatchLen < MaxLen && Src[Prev + MatchLen] == Src[Pos + MatchLen]) {
      ++MatchLen;
    }
    return MatchLen;
  };
  auto BestMatch = [&](size_t Pos, size_t& OutPrev) noexcept -> size_t {
    uint32_t Cur4 = 0U;
    std::memcpy(&Cur4, Src + Pos, 4U);
    const uint32_t H = ((Cur4 * 2654435761U) >> 19) & (kHashSize - 1U);
    const uint32_t P0 = Table[H][0];
    const uint32_t P1 = Table[H][1];
    Table[H][1] = P0;
    Table[H][0] = CurBase + static_cast<uint32_t>(Pos);
    const size_t L0 = MatchAt(Pos, P0, Cur4);
    const size_t L1 = MatchAt(Pos, P1, Cur4);
    if (L1 > L0) {
      OutPrev = static_cast<size_t>(P1 - CurBase);
      return L1;
    }
    OutPrev = (P0 >= CurBase) ? static_cast<size_t>(P0 - CurBase) : 0U;
    return L0;
  };
  size_t Pos = 0U;
  size_t LitStart = 0U;
  const size_t Limit = (SrcLen >= 4U) ? (SrcLen - 3U) : 0U;
  while (Pos < Limit) {
    size_t Prev = 0U;
    size_t MatchLen = BestMatch(Pos, Prev);
    if (MatchLen >= 4U) {
      // 1-step lazy match (same wire format, zero decode overhead).
      while (MatchLen < 131U && Pos + 1U < Limit) {
        size_t NextPrev = 0U;
        const size_t NextLen = BestMatch(Pos + 1U, NextPrev);
        if (NextLen > MatchLen + 1U) {
          ++Pos;
          Prev = NextPrev;
          MatchLen = NextLen;
          continue;
        }
        break;
      }
      FlushLZLiteralsRaw(Src, LitStart, Pos, OutPtr);
      const uint16_t Dist = static_cast<uint16_t>(Pos - Prev);
      OutPtr[0] = static_cast<uint8_t>(0x80U | (MatchLen - 4U));
      OutPtr[1] = static_cast<uint8_t>(Dist & 0xFFU);
      OutPtr[2] = static_cast<uint8_t>((Dist >> 8) & 0xFFU);
      OutPtr += 3U;
      Pos += MatchLen;
      LitStart = Pos;
      continue;
    }
    ++Pos;
  }
  FlushLZLiteralsRaw(Src, LitStart, SrcLen, OutPtr);
  return static_cast<size_t>(OutPtr - OutBuf);
}

// Fast 1-way greedy LZ77 encoder for opt-in ExportWireMode::FastLZ (Z3 W477):
// emits the exact same LZ77 token stream as CompressLZ77Raw (zero decoder changes).
size_t CompressLZ77WireFast(const uint8_t* Src, size_t SrcLen, uint8_t* OutBuf) noexcept {
  const uint64_t RawLen64 = static_cast<uint64_t>(SrcLen);
  std::memcpy(OutBuf, &RawLen64, sizeof(RawLen64));
  uint8_t* OutPtr = OutBuf + sizeof(RawLen64);
  if (SrcLen == 0U) {
    return sizeof(RawLen64);
  }
  constexpr uint32_t kHashSize = 8192U;
  thread_local uint32_t Table[kHashSize];
  thread_local uint32_t BaseOff = 0U;
  if (BaseOff == 0U || SrcLen >= 0x6F000000ULL || BaseOff > 0x6F000000U - static_cast<uint32_t>(SrcLen)) {
    std::memset(Table, 0, sizeof(Table));
    BaseOff = 1U;
  }
  const uint32_t CurBase = BaseOff;
  if (SrcLen < 0x6F000000ULL) {
    BaseOff += static_cast<uint32_t>(SrcLen) + 65536U;
  }
  size_t Pos = 0U;
  size_t LitStart = 0U;
  const size_t Limit = (SrcLen >= 4U) ? (SrcLen - 3U) : 0U;
  while (Pos < Limit) {
    uint32_t Cur4 = 0U;
    std::memcpy(&Cur4, Src + Pos, 4U);
    const uint32_t H = ((Cur4 * 2654435761U) >> 19) & (kHashSize - 1U);
    const uint32_t PrevStamped = Table[H];
    Table[H] = CurBase + static_cast<uint32_t>(Pos);
    if (PrevStamped >= CurBase) {
      const size_t Prev = static_cast<size_t>(PrevStamped - CurBase);
      if (Pos > Prev && (Pos - Prev) <= 65535U) {
        uint32_t Prev4 = 0U;
        std::memcpy(&Prev4, Src + Prev, 4U);
        if (Prev4 == Cur4) {
          size_t MaxLen = SrcLen - Pos;
          if (MaxLen > 131U) { MaxLen = 131U; }
          size_t MatchLen = 4U;
          while (MatchLen + 8U <= MaxLen) {
            uint64_t A = 0ULL, B = 0ULL;
            std::memcpy(&A, Src + Prev + MatchLen, 8U);
            std::memcpy(&B, Src + Pos + MatchLen, 8U);
            const uint64_t Diff = A ^ B;
            if (Diff != 0ULL) {
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
              MatchLen += static_cast<size_t>(__builtin_ctzll(Diff) >> 3);
              break;
#else
              break;
#endif
            }
            MatchLen += 8U;
          }
          if (MatchLen + 4U <= MaxLen) {
            uint32_t A32 = 0U, B32 = 0U;
            std::memcpy(&A32, Src + Prev + MatchLen, 4U);
            std::memcpy(&B32, Src + Pos + MatchLen, 4U);
            if (A32 == B32) {
              MatchLen += 4U;
            }
          }
          while (MatchLen < MaxLen && Src[Prev + MatchLen] == Src[Pos + MatchLen]) {
            ++MatchLen;
          }
          FlushLZLiteralsRaw(Src, LitStart, Pos, OutPtr);
          const uint16_t Dist = static_cast<uint16_t>(Pos - Prev);
          OutPtr[0] = static_cast<uint8_t>(0x80U | (MatchLen - 4U));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
          std::memcpy(OutPtr + 1U, &Dist, 2U);
#else
          OutPtr[1] = static_cast<uint8_t>(Dist & 0xFFU);
          OutPtr[2] = static_cast<uint8_t>((Dist >> 8) & 0xFFU);
#endif
          OutPtr += 3U;
          Pos += MatchLen;
          LitStart = Pos;
          continue;
        }
      }
    }
    // Capped LZ4-style acceleration on incompressible literal runs (Z3 W490):
    // keeps step=1 for first 32 literal bytes, ramps up to step=8 afterwards.
    Pos += std::min<size_t>(1U + ((Pos - LitStart) >> 5), 8U);
  }
  FlushLZLiteralsRaw(Src, LitStart, SrcLen, OutPtr);
  return static_cast<size_t>(OutPtr - OutBuf);
}

// Safe zero-UB LZ77 match copy helpers (Z3 W469):
//  - CopyLZMatchFast16: caller guarantees Dist > 0, MatchLen >= 4, OutRem >= 16,
//    MatchLen <= OutRem, and Dist <= OutPtr - Dst. May write up to 16B total
//    (strictly within [OutPtr, OutPtr + 16) <= OutEnd) for short matches.
//  - CopyLZMatchExact: writes EXACTLY MatchLen bytes (zero slack past MatchLen).
inline void CopyLZMatchFast16(uint8_t* OutPtr, size_t Dist, size_t MatchLen) noexcept {
  const uint8_t* Src = OutPtr - Dist;
  if (Dist >= 32U && MatchLen > 32U) {
    // Non-overlapping 32B wild-copy fast path (exact bounds <= MatchLen — Z3 W489).
    size_t K = 0U;
    while (K + 32U <= MatchLen) {
      std::memcpy(OutPtr + K, Src + K, 32U);
      K += 32U;
    }
    if (K + 16U <= MatchLen) {
      std::memcpy(OutPtr + K, Src + K, 16U);
      K += 16U;
    }
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 16U, Src + MatchLen - 16U, 16U);
    }
    return;
  }
  if (Dist >= 16U) {
    if (MatchLen <= 16U) {
      std::memcpy(OutPtr, Src, 16U);
      return;
    }
    if (MatchLen <= 32U) {
      std::memcpy(OutPtr, Src, 16U);
      std::memcpy(OutPtr + MatchLen - 16U, Src + MatchLen - 16U, 16U);
      return;
    }
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, Src + K, 16U);
      K += 16U;
    } while (K + 16U <= MatchLen);
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 16U, Src + MatchLen - 16U, 16U);
    }
    return;
  }
  if (Dist == 8U) {
    // Register-broadcast 64-bit fill avoids store-to-load stalls on Src (Z3 W489).
    uint64_t Pat = 0ULL;
    std::memcpy(&Pat, Src, 8U);
    if (MatchLen <= 16U) {
      std::memcpy(OutPtr, &Pat, 8U);
      if (MatchLen > 8U) {
        std::memcpy(OutPtr + 8U, &Pat, 8U);
      }
      return;
    }
    size_t K = 0U;
    while (K + 16U <= MatchLen) {
      std::memcpy(OutPtr + K, &Pat, 8U);
      std::memcpy(OutPtr + K + 8U, &Pat, 8U);
      K += 16U;
    }
    if (K + 8U <= MatchLen) {
      std::memcpy(OutPtr + K, &Pat, 8U);
      K += 8U;
    }
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 8U, &Pat, 8U);
    }
    return;
  }
  if (Dist > 8U) {
    if (MatchLen <= 8U) {
      std::memcpy(OutPtr, Src, 8U);
      return;
    }
    if (MatchLen <= 16U) {
      std::memcpy(OutPtr, Src, 8U);
      std::memcpy(OutPtr + 8U, Src + 8U, 8U);
      return;
    }
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, Src + K, 8U);
      K += 8U;
    } while (K + 8U <= MatchLen);
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 8U, Src + MatchLen - 8U, 8U);
    }
    return;
  }
  if (Dist == 1U) {
    if (MatchLen <= 16U) {
      const uint64_t Pat = static_cast<uint64_t>(Src[0]) * 0x0101010101010101ULL;
      std::memcpy(OutPtr, &Pat, 8U);
      if (MatchLen > 8U) {
        std::memcpy(OutPtr + 8U, &Pat, 8U);
      }
      return;
    }
    std::memset(OutPtr, Src[0], MatchLen);
    return;
  }
  if (Dist == 2U) {
    uint16_t V16 = 0U;
    std::memcpy(&V16, Src, 2U);
    const uint64_t Pat = static_cast<uint64_t>(V16) * 0x0001000100010001ULL;
    if (MatchLen <= 16U) {
      std::memcpy(OutPtr, &Pat, 8U);
      if (MatchLen > 8U) {
        std::memcpy(OutPtr + 8U, &Pat, 8U);
      }
      return;
    }
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, &Pat, 8U);
      K += 8U;
    } while (K + 8U <= MatchLen);
    while (K < MatchLen) {
      OutPtr[K] = Src[K & 1U];
      ++K;
    }
    return;
  }
  if (Dist == 4U) {
    uint32_t V32 = 0U;
    std::memcpy(&V32, Src, 4U);
    const uint64_t Pat = static_cast<uint64_t>(V32) | (static_cast<uint64_t>(V32) << 32);
    if (MatchLen <= 16U) {
      std::memcpy(OutPtr, &Pat, 8U);
      if (MatchLen > 8U) {
        std::memcpy(OutPtr + 8U, &Pat, 8U);
      }
      return;
    }
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, &Pat, 8U);
      K += 8U;
    } while (K + 8U <= MatchLen);
    while (K < MatchLen) {
      OutPtr[K] = Src[K & 3U];
      ++K;
    }
    return;
  }
  // Dist == 3, 5, 6, 7: periodic 8B/16B fill (zero byte-at-a-time loop — Z3 W489).
  uint8_t T[16] {};
  for (size_t I = 0U; I < Dist; ++I) {
    T[I] = Src[I];
  }
  for (size_t I = Dist; I < 16U; ++I) {
    T[I] = T[I - Dist];
  }
  if (MatchLen <= 16U) {
    std::memcpy(OutPtr, T, 16U);
    return;
  }
  size_t K = 0U;
  while (K + 8U <= MatchLen) {
    std::memcpy(OutPtr + K, T, 8U);
    K += Dist;
  }
  for (; K < MatchLen; ++K) {
    OutPtr[K] = Src[K];
  }
}

inline void CopyLZMatchExact(uint8_t* OutPtr, size_t Dist, size_t MatchLen) noexcept {
  const uint8_t* Src = OutPtr - Dist;
  if (Dist >= 16U && MatchLen >= 16U) {
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, Src + K, 16U);
      K += 16U;
    } while (K + 16U <= MatchLen);
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 16U, Src + MatchLen - 16U, 16U);
    }
    return;
  }
  if (Dist >= 8U && MatchLen >= 8U) {
    size_t K = 0U;
    do {
      std::memcpy(OutPtr + K, Src + K, 8U);
      K += 8U;
    } while (K + 8U <= MatchLen);
    if (K < MatchLen) {
      std::memcpy(OutPtr + MatchLen - 8U, Src + MatchLen - 8U, 8U);
    }
    return;
  }
  if (Dist == 1U) {
    std::memset(OutPtr, Src[0], MatchLen);
    return;
  }
  if (Dist == 2U) {
    uint16_t V16 = 0U;
    std::memcpy(&V16, Src, 2U);
    const uint64_t Pat = static_cast<uint64_t>(V16) * 0x0001000100010001ULL;
    size_t K = 0U;
    while (K + 8U <= MatchLen) {
      std::memcpy(OutPtr + K, &Pat, 8U);
      K += 8U;
    }
    while (K < MatchLen) {
      OutPtr[K] = Src[K & 1U];
      ++K;
    }
    return;
  }
  if (Dist == 4U) {
    uint32_t V32 = 0U;
    std::memcpy(&V32, Src, 4U);
    const uint64_t Pat = static_cast<uint64_t>(V32) | (static_cast<uint64_t>(V32) << 32);
    size_t K = 0U;
    while (K + 8U <= MatchLen) {
      std::memcpy(OutPtr + K, &Pat, 8U);
      K += 8U;
    }
    while (K < MatchLen) {
      OutPtr[K] = Src[K & 3U];
      ++K;
    }
    return;
  }
  for (size_t K = 0U; K < MatchLen; ++K) {
    OutPtr[K] = Src[K];
  }
}

bool DecompressLZ77Raw(const uint8_t* In, size_t InSize, size_t RawLen, uint8_t* Dst) noexcept {
  if (!In || InSize < sizeof(uint64_t) || (RawLen > 0U && !Dst)) {
    return false;
  }
  const uint8_t* InPtr = In + sizeof(uint64_t);
  const uint8_t* const InEnd = In + InSize;
  uint8_t* OutPtr = Dst;
  uint8_t* const OutEnd = Dst + RawLen;
  // Phase 1a: fast unguarded loop when >=132B output and >=130B input remain.
  while (static_cast<size_t>(OutEnd - OutPtr) >= 132U && static_cast<size_t>(InEnd - InPtr) >= 130U) {
    const uint8_t Tag = *InPtr++;
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen <= 8U) {
        std::memcpy(OutPtr, InPtr, 8U);
      } else if (LitLen <= 16U) {
        std::memcpy(OutPtr, InPtr, 16U);
      } else if (LitLen <= 32U) {
        std::memcpy(OutPtr, InPtr, 16U);
        std::memcpy(OutPtr + LitLen - 16U, InPtr + LitLen - 16U, 16U);
      } else {
        std::memcpy(OutPtr, InPtr, LitLen);
      }
      InPtr += LitLen;
      OutPtr += LitLen;
    } else {
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      const size_t Dist = static_cast<size_t>(InPtr[0]) |
                          (static_cast<size_t>(InPtr[1]) << 8);
      InPtr += 2U;
      if (Dist == 0U || Dist > static_cast<size_t>(OutPtr - Dst)) {
        return false;
      }
      CopyLZMatchFast16(OutPtr, Dist, MatchLen);
      OutPtr += MatchLen;
    }
  }
  // Phase 1b: safe 8B/16B interior fast loop while >=16B output and >=17B input remain
  // (17B guarantees >=16B readable payload after the 1B Tag byte — zero over-read).
  while (static_cast<size_t>(OutEnd - OutPtr) >= 16U && static_cast<size_t>(InEnd - InPtr) >= 17U) {
    const uint8_t Tag = *InPtr++;
    const size_t OutRem = static_cast<size_t>(OutEnd - OutPtr);
    const size_t InRem = static_cast<size_t>(InEnd - InPtr);
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen <= 8U) {
        std::memcpy(OutPtr, InPtr, 8U);
      } else if (LitLen <= 16U) {
        std::memcpy(OutPtr, InPtr, 16U);
      } else {
        if (LitLen > InRem || LitLen > OutRem) {
          return false;
        }
        std::memcpy(OutPtr, InPtr, LitLen);
      }
      InPtr += LitLen;
      OutPtr += LitLen;
    } else {
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      const size_t Dist = static_cast<size_t>(InPtr[0]) |
                          (static_cast<size_t>(InPtr[1]) << 8);
      InPtr += 2U;
      if (Dist == 0U || Dist > static_cast<size_t>(OutPtr - Dst) || MatchLen > OutRem) {
        return false;
      }
      CopyLZMatchFast16(OutPtr, Dist, MatchLen);
      OutPtr += MatchLen;
    }
  }
  // Phase 2: exact boundary-safe tail (<=16B remaining in input or output).
  while (OutPtr < OutEnd) {
    if (InPtr >= InEnd) {
      return false;
    }
    const uint8_t Tag = *InPtr++;
    const size_t OutRem = static_cast<size_t>(OutEnd - OutPtr);
    const size_t InRem = static_cast<size_t>(InEnd - InPtr);
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen > InRem || LitLen > OutRem) {
        return false;
      }
      std::memcpy(OutPtr, InPtr, LitLen);
      InPtr += LitLen;
      OutPtr += LitLen;
    } else {
      if (InRem < 2U) {
        return false;
      }
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      const size_t Dist = static_cast<size_t>(InPtr[0]) |
                          (static_cast<size_t>(InPtr[1]) << 8);
      InPtr += 2U;
      const size_t OutPos = static_cast<size_t>(OutPtr - Dst);
      if (Dist == 0U || Dist > OutPos || MatchLen > OutRem) {
        return false;
      }
      CopyLZMatchExact(OutPtr, Dist, MatchLen);
      OutPtr += MatchLen;
    }
  }
  return InPtr == InEnd;
}

// Zero-scratch split-buffer LZ77 decompress straight into OutRebound.Data +
// OutRebound.ListData (eliminates ~6.5 KiB scratch write + memcpy — Z3 W458 / W469).
bool DecompressLZ77ToSplitRaw(const uint8_t* In, size_t InSize,
                              uint8_t* DataDst, size_t DataLen,
                              uint8_t* ListDst, size_t ListLen) noexcept {
  if (!In || InSize < sizeof(uint64_t) ||
      DataLen > std::numeric_limits<size_t>::max() - ListLen ||
      (DataLen > 0U && !DataDst) || (ListLen > 0U && !ListDst)) {
    return false;
  }
  const uint8_t* InPtr = In + sizeof(uint64_t);
  const uint8_t* const InEnd = In + InSize;
  size_t OutPos = 0U;
  const size_t TotalLen = DataLen + ListLen;
  // Phase 1a: fast unguarded loop wholly inside DataDst.
  if (DataLen >= 132U && static_cast<size_t>(InEnd - InPtr) >= 130U) {
    const size_t SafeData = DataLen - 132U;
    const uint8_t* const SafeIn = InEnd - 130U;
    while (OutPos <= SafeData && InPtr <= SafeIn) {
      const uint8_t Tag = *InPtr++;
      uint8_t* const OutPtr = DataDst + OutPos;
      if ((Tag & 0x80U) == 0U) {
        const size_t LitLen = static_cast<size_t>(Tag) + 1U;
        if (LitLen <= 16U) {
          std::memcpy(OutPtr, InPtr, 16U);
        } else if (LitLen <= 32U) {
          std::memcpy(OutPtr, InPtr, 16U);
          std::memcpy(OutPtr + 16U, InPtr + 16U, 16U);
        } else {
          // Safe inlined 16B wild-copy (LitLen <= 128, >= 129B input & >= 132B output remain — Z3 W488).
          size_t K = 0U;
          do {
            std::memcpy(OutPtr + K, InPtr + K, 16U);
            K += 16U;
          } while (K < LitLen);
        }
        InPtr += LitLen;
        OutPos += LitLen;
      } else {
        const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
        uint16_t Dist16 = 0U;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        std::memcpy(&Dist16, InPtr, 2U);
#else
        Dist16 = static_cast<uint16_t>(static_cast<uint16_t>(InPtr[0]) |
                                       (static_cast<uint16_t>(InPtr[1]) << 8));
#endif
        const size_t Dist = static_cast<size_t>(Dist16);
        InPtr += 2U;
        if (Dist == 0U || Dist > OutPos) {
          return false;
        }
        CopyLZMatchFast16(OutPtr, Dist, MatchLen);
        OutPos += MatchLen;
      }
    }
  }
  // Phase 1b: safe 16B interior loop inside DataDst down to 16B remaining
  // (17B input guarantees >=16B readable payload after the 1B Tag — zero over-read).
  while (OutPos < DataLen && DataLen - OutPos >= 16U && static_cast<size_t>(InEnd - InPtr) >= 17U) {
    const uint8_t Tag = *InPtr;
    const size_t DataRem = DataLen - OutPos;
    const size_t InRem = static_cast<size_t>(InEnd - InPtr) - 1U;
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen > DataRem) {
        break;
      }
      if (LitLen > InRem) {
        return false;
      }
      ++InPtr;
      if (LitLen <= 16U) {
        std::memcpy(DataDst + OutPos, InPtr, 16U);
      } else {
        std::memcpy(DataDst + OutPos, InPtr, LitLen);
      }
      InPtr += LitLen;
      OutPos += LitLen;
    } else {
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      if (MatchLen > DataRem) {
        break;
      }
      uint16_t Dist16 = 0U;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      std::memcpy(&Dist16, InPtr + 1U, 2U);
#else
      Dist16 = static_cast<uint16_t>(static_cast<uint16_t>(InPtr[1]) |
                                     (static_cast<uint16_t>(InPtr[2]) << 8));
#endif
      const size_t Dist = static_cast<size_t>(Dist16);
      if (Dist == 0U || Dist > OutPos) {
        return false;
      }
      InPtr += 3U;
      CopyLZMatchFast16(DataDst + OutPos, Dist, MatchLen);
      OutPos += MatchLen;
    }
  }
  // Phase 1c: fast unguarded interior loop wholly inside ListDst (Z3 W487/W488).
  // Eliminates 4 boundary/cross-buffer branches per token across ListDst.
  if (OutPos >= DataLen && ListLen >= 132U && static_cast<size_t>(InEnd - InPtr) >= 130U) {
    size_t ListOff = OutPos - DataLen;
    const size_t SafeList = ListLen - 132U;
    const uint8_t* const SafeIn = InEnd - 130U;
    while (ListOff <= SafeList && InPtr <= SafeIn) {
      const uint8_t Tag = *InPtr++;
      uint8_t* const OutPtr = ListDst + ListOff;
      if ((Tag & 0x80U) == 0U) {
        const size_t LitLen = static_cast<size_t>(Tag) + 1U;
        if (LitLen <= 16U) {
          std::memcpy(OutPtr, InPtr, 16U);
        } else if (LitLen <= 32U) {
          std::memcpy(OutPtr, InPtr, 16U);
          std::memcpy(OutPtr + 16U, InPtr + 16U, 16U);
        } else {
          size_t K = 0U;
          do {
            std::memcpy(OutPtr + K, InPtr + K, 16U);
            K += 16U;
          } while (K < LitLen);
        }
        InPtr += LitLen;
        ListOff += LitLen;
        OutPos += LitLen;
      } else {
        const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
        uint16_t Dist16 = 0U;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        std::memcpy(&Dist16, InPtr, 2U);
#else
        Dist16 = static_cast<uint16_t>(static_cast<uint16_t>(InPtr[0]) |
                                       (static_cast<uint16_t>(InPtr[1]) << 8));
#endif
        const size_t Dist = static_cast<size_t>(Dist16);
        InPtr += 2U;
        if (Dist == 0U || Dist > OutPos) {
          return false;
        }
        if (Dist <= ListOff) {
          CopyLZMatchFast16(OutPtr, Dist, MatchLen);
        } else {
          const size_t SrcPos = OutPos - Dist;
          if (SrcPos + MatchLen <= DataLen) {
            std::memcpy(OutPtr, DataDst + SrcPos, MatchLen);
          } else {
            for (size_t K = 0U; K < MatchLen; ++K) {
              const size_t SP = SrcPos + K;
              OutPtr[K] = (SP < DataLen) ? DataDst[SP] : ListDst[SP - DataLen];
            }
          }
        }
        ListOff += MatchLen;
        OutPos += MatchLen;
      }
    }
  }
  // Phase 1d: safe 16B interior loop inside ListDst down to 16B remaining (Z3 W488).
  // Mirrors Phase 1b so small/medium compressed IR List tails skip byte-safe Phase 2.
  while (OutPos >= DataLen) {
    const size_t ListOff = OutPos - DataLen;
    const size_t ListRem = ListLen - ListOff;
    if (ListRem < 16U || static_cast<size_t>(InEnd - InPtr) < 17U) {
      break;
    }
    const uint8_t Tag = *InPtr;
    const size_t InRem = static_cast<size_t>(InEnd - InPtr) - 1U;
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen > ListRem) {
        break;
      }
      if (LitLen > InRem) {
        return false;
      }
      ++InPtr;
      if (LitLen <= 16U) {
        std::memcpy(ListDst + ListOff, InPtr, 16U);
      } else {
        std::memcpy(ListDst + ListOff, InPtr, LitLen);
      }
      InPtr += LitLen;
      OutPos += LitLen;
    } else {
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      if (MatchLen > ListRem) {
        break;
      }
      uint16_t Dist16 = 0U;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      std::memcpy(&Dist16, InPtr + 1U, 2U);
#else
      Dist16 = static_cast<uint16_t>(static_cast<uint16_t>(InPtr[1]) |
                                     (static_cast<uint16_t>(InPtr[2]) << 8));
#endif
      const size_t Dist = static_cast<size_t>(Dist16);
      if (Dist == 0U || Dist > OutPos) {
        return false;
      }
      if (Dist > ListOff) {
        break;
      }
      InPtr += 3U;
      CopyLZMatchFast16(ListDst + ListOff, Dist, MatchLen);
      OutPos += MatchLen;
    }
  }
  // Phase 2: exact boundary-safe tail covering end of DataDst + ListDst.
  while (OutPos < TotalLen) {
    if (InPtr >= InEnd) {
      return false;
    }
    const uint8_t Tag = *InPtr++;
    const size_t OutRem = TotalLen - OutPos;
    const size_t InRem = static_cast<size_t>(InEnd - InPtr);
    if ((Tag & 0x80U) == 0U) {
      const size_t LitLen = static_cast<size_t>(Tag) + 1U;
      if (LitLen > InRem || LitLen > OutRem) {
        return false;
      }
      if (OutPos + LitLen <= DataLen) {
        std::memcpy(DataDst + OutPos, InPtr, LitLen);
      } else if (OutPos >= DataLen) {
        const size_t ListOff = OutPos - DataLen;
        if (LitLen <= 8U && InRem >= 8U && ListLen - ListOff >= 8U) {
          std::memcpy(ListDst + ListOff, InPtr, 8U);
        } else if (LitLen <= 16U && InRem >= 16U && ListLen - ListOff >= 16U) {
          std::memcpy(ListDst + ListOff, InPtr, 16U);
        } else {
          std::memcpy(ListDst + ListOff, InPtr, LitLen);
        }
      } else {
        const size_t First = DataLen - OutPos;
        std::memcpy(DataDst + OutPos, InPtr, First);
        std::memcpy(ListDst, InPtr + First, LitLen - First);
      }
      InPtr += LitLen;
      OutPos += LitLen;
    } else {
      if (InRem < 2U) {
        return false;
      }
      const size_t MatchLen = static_cast<size_t>(Tag & 0x7FU) + 4U;
      const size_t Dist = static_cast<size_t>(InPtr[0]) |
                          (static_cast<size_t>(InPtr[1]) << 8);
      InPtr += 2U;
      if (Dist == 0U || Dist > OutPos || MatchLen > OutRem) {
        return false;
      }
      const size_t SrcPos = OutPos - Dist;
      if (OutPos + MatchLen <= DataLen) {
        CopyLZMatchExact(DataDst + OutPos, Dist, MatchLen);
      } else if (OutPos >= DataLen && SrcPos >= DataLen) {
        uint8_t* OutPtr = ListDst + (OutPos - DataLen);
        if (ListLen - (OutPos - DataLen) >= 16U) {
          CopyLZMatchFast16(OutPtr, Dist, MatchLen);
        } else {
          CopyLZMatchExact(OutPtr, Dist, MatchLen);
        }
      } else if (OutPos >= DataLen && SrcPos + MatchLen <= DataLen) {
        std::memcpy(ListDst + (OutPos - DataLen), DataDst + SrcPos, MatchLen);
      } else {
        for (size_t K = 0U; K < MatchLen; ++K) {
          const size_t SP = SrcPos + K;
          const size_t DP = OutPos + K;
          const uint8_t B = (SP < DataLen) ? DataDst[SP] : ListDst[SP - DataLen];
          if (DP < DataLen) { DataDst[DP] = B; } else { ListDst[DP - DataLen] = B; }
        }
      }
      OutPos += MatchLen;
    }
  }
  return InPtr == InEnd;
}

// MIT-clean length-limited canonical Huffman (max 12-bit code, 4096-entry flat decode table).
constexpr uint32_t kHuffMaxBits = 12U;
constexpr uint32_t kHuffTableSize = 1U << kHuffMaxBits;

struct HuffCode {
  uint16_t Code {0};
  uint8_t Len {0};
};

void BuildCanonicalHuffCodes(const uint8_t Lens[256], HuffCode OutCodes[256]) noexcept {
  uint32_t Count[kHuffMaxBits + 1U] {};
  for (uint32_t S = 0U; S < 256U; ++S) {
    if (Lens[S] > 0U && Lens[S] <= kHuffMaxBits) {
      ++Count[Lens[S]];
    }
  }
  uint32_t NextCode[kHuffMaxBits + 1U] {};
  uint32_t Code = 0U;
  for (uint32_t Bits = 1U; Bits <= kHuffMaxBits; ++Bits) {
    Code = (Code + Count[Bits - 1U]) << 1;
    NextCode[Bits] = Code;
  }
  for (uint32_t S = 0U; S < 256U; ++S) {
    const uint8_t L = Lens[S];
    OutCodes[S] = (L > 0U && L <= kHuffMaxBits)
        ? HuffCode{static_cast<uint16_t>(NextCode[L]++), L}
        : HuffCode{0U, 0U};
  }
}

void ComputeHuffLengths(const uint32_t Freq[256], uint8_t OutLens[256]) noexcept {
  std::memset(OutLens, 0, 256U);
  uint32_t ActiveSyms[256];
  uint32_t NumActive = 0U;
  for (uint32_t S = 0U; S < 256U; ++S) {
    if (Freq[S] > 0U) { ActiveSyms[NumActive++] = S; }
  }
  if (NumActive == 0U) { return; }
  if (NumActive == 1U) {
    OutLens[ActiveSyms[0]] = 1U;
    return;
  }
  struct Node {
    uint64_t Weight;
    int32_t Parent;
    uint32_t Sym;
    bool Used;
  };
  Node Nodes[512];
  uint32_t N = 0U;
  for (uint32_t I = 0U; I < NumActive; ++I) {
    Nodes[N++] = {static_cast<uint64_t>(Freq[ActiveSyms[I]]), -1, ActiveSyms[I], false};
  }
  for (uint32_t Step = 0U; Step < NumActive - 1U; ++Step) {
    int32_t A = -1, B = -1;
    for (uint32_t I = 0U; I < N; ++I) {
      if (Nodes[I].Used) { continue; }
      if (A < 0 || Nodes[I].Weight < Nodes[A].Weight) { B = A; A = static_cast<int32_t>(I); }
      else if (B < 0 || Nodes[I].Weight < Nodes[B].Weight) { B = static_cast<int32_t>(I); }
    }
    Nodes[A].Used = true;
    Nodes[B].Used = true;
    Nodes[A].Parent = static_cast<int32_t>(N);
    Nodes[B].Parent = static_cast<int32_t>(N);
    Nodes[N++] = {Nodes[A].Weight + Nodes[B].Weight, -1, 0U, false};
  }
  uint32_t MaxDepth = 0U;
  for (uint32_t I = 0U; I < NumActive; ++I) {
    uint32_t D = 0U;
    int32_t Cur = Nodes[I].Parent;
    while (Cur >= 0) { ++D; Cur = Nodes[Cur].Parent; }
    OutLens[Nodes[I].Sym] = static_cast<uint8_t>((D > kHuffMaxBits) ? kHuffMaxBits : D);
    if (D > MaxDepth) { MaxDepth = D; }
  }
  if (MaxDepth > kHuffMaxBits) {
    // Package-free Kraft-budget fixup guaranteeing valid prefix-free <= 12-bit tree.
    uint32_t Kraft = 0U;
    for (uint32_t I = 0U; I < NumActive; ++I) {
      Kraft += 1U << (kHuffMaxBits - OutLens[ActiveSyms[I]]);
    }
    while (Kraft > kHuffTableSize) {
      int32_t Best = -1;
      for (uint32_t I = 0U; I < NumActive; ++I) {
        const uint8_t L = OutLens[ActiveSyms[I]];
        if (L < kHuffMaxBits) {
          if (Best < 0 || L > OutLens[ActiveSyms[Best]] ||
              (L == OutLens[ActiveSyms[Best]] && Freq[ActiveSyms[I]] < Freq[ActiveSyms[Best]])) {
            Best = static_cast<int32_t>(I);
          }
        }
      }
      if (Best < 0) { break; }
      const uint32_t Sym = ActiveSyms[Best];
      Kraft -= 1U << (kHuffMaxBits - OutLens[Sym] - 1U);
      ++OutLens[Sym];
    }
    // Re-tighten if clamping left any slack (still valid either way, tighter is better).
    while (Kraft < kHuffTableSize) {
      int32_t Best = -1;
      for (uint32_t I = 0U; I < NumActive; ++I) {
        const uint32_t Sym = ActiveSyms[I];
        const uint8_t L = OutLens[Sym];
        if (L > 1U) {
          const uint32_t Add = 1U << (kHuffMaxBits - L);
          if (Kraft + Add <= kHuffTableSize) {
            if (Best < 0 || Freq[Sym] > Freq[ActiveSyms[Best]]) {
              Best = static_cast<int32_t>(I);
            }
          }
        }
      }
      if (Best < 0) { break; }
      const uint32_t Sym = ActiveSyms[Best];
      Kraft += 1U << (kHuffMaxBits - OutLens[Sym]);
      --OutLens[Sym];
    }
  }
}

inline uint64_t ReadBE64(const uint8_t* P) noexcept {
  uint64_t W = 0ULL;
  std::memcpy(&W, P, 8U);
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  return __builtin_bswap64(W);
#else
  return (static_cast<uint64_t>(P[0]) << 56) | (static_cast<uint64_t>(P[1]) << 48) |
         (static_cast<uint64_t>(P[2]) << 40) | (static_cast<uint64_t>(P[3]) << 32) |
         (static_cast<uint64_t>(P[4]) << 24) | (static_cast<uint64_t>(P[5]) << 16) |
         (static_cast<uint64_t>(P[6]) << 8) | static_cast<uint64_t>(P[7]);
#endif
}

inline void WriteBE64(uint8_t* P, uint64_t W) noexcept {
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  W = __builtin_bswap64(W);
  std::memcpy(P, &W, 8U);
#else
  P[0] = static_cast<uint8_t>((W >> 56) & 0xFFU); P[1] = static_cast<uint8_t>((W >> 48) & 0xFFU);
  P[2] = static_cast<uint8_t>((W >> 40) & 0xFFU); P[3] = static_cast<uint8_t>((W >> 32) & 0xFFU);
  P[4] = static_cast<uint8_t>((W >> 24) & 0xFFU); P[5] = static_cast<uint8_t>((W >> 16) & 0xFFU);
  P[6] = static_cast<uint8_t>((W >> 8) & 0xFFU); P[7] = static_cast<uint8_t>(W & 0xFFU);
#endif
}

inline uint32_t ReadBE32(const uint8_t* P) noexcept {
  uint32_t W = 0U;
  std::memcpy(&W, P, 4U);
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  return __builtin_bswap32(W);
#else
  return (static_cast<uint32_t>(P[0]) << 24) |
         (static_cast<uint32_t>(P[1]) << 16) |
         (static_cast<uint32_t>(P[2]) << 8) |
         static_cast<uint32_t>(P[3]);
#endif
}

inline void WriteBE32(uint8_t* P, uint32_t W) noexcept {
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  W = __builtin_bswap32(W);
  std::memcpy(P, &W, 4U);
#else
  P[0] = static_cast<uint8_t>((W >> 24) & 0xFFU);
  P[1] = static_cast<uint8_t>((W >> 16) & 0xFFU);
  P[2] = static_cast<uint8_t>((W >> 8) & 0xFFU);
  P[3] = static_cast<uint8_t>(W & 0xFFU);
#endif
}

// 4-way interleaved (contiguous quarters) canonical Huffman decode (breaks serial
// ~8-cycle/byte dependency chain into 4 independent OoO lanes — Z3 W458).
bool DecompressCanonicalHuffRaw(const uint8_t* In, size_t InSize,
                                size_t RawLen, uint8_t* Dst) noexcept {
  if (RawLen == 0U) {
    return InSize == 0U;
  }
  if (InSize < 2U) {
    return false;
  }
  uint16_t NumSyms = 0U;
  std::memcpy(&NumSyms, In, 2U);
  const size_t TableHdr = 2U + static_cast<size_t>(NumSyms) * 2U;
  if (NumSyms == 0U || NumSyms > 256U || InSize < TableHdr + 16U) {
    return false;
  }
  uint8_t Lens[256] {};
  uint32_t Kraft = 0U;
  size_t Off = 2U;
  for (uint16_t I = 0U; I < NumSyms; ++I) {
    const uint8_t Sym = In[Off++];
    const uint8_t Len = In[Off++];
    if (Lens[Sym] != 0U || Len == 0U || Len > kHuffMaxBits) {
      return false;
    }
    Lens[Sym] = Len;
    Kraft += 1U << (kHuffMaxBits - Len);
  }
  if ((NumSyms == 1U && Kraft != (kHuffTableSize >> 1)) ||
      (NumSyms > 1U && Kraft != kHuffTableSize)) {
    return false;
  }
  const size_t TableEnd = TableHdr + 16U;
  uint32_t LaneCompLen[4] {};
  size_t TotalComp = 0U;
  for (int L = 0; L < 4; ++L) {
    std::memcpy(&LaneCompLen[L], In + Off, 4U);
    Off += 4U;
    if (LaneCompLen[L] > InSize - TableEnd - TotalComp) {
      return false;
    }
    TotalComp += LaneCompLen[L];
  }
  if (TableEnd + TotalComp != InSize) {
    return false;
  }
  HuffCode Codes[256];
  BuildCanonicalHuffCodes(Lens, Codes);
  thread_local uint16_t DecTable[kHuffTableSize];
  if (NumSyms == 1U) {
    std::memset(DecTable, 0, sizeof(DecTable));
  }
  for (uint32_t S = 0U; S < 256U; ++S) {
    const uint8_t L = Codes[S].Len;
    if (L == 0U) { continue; }
    const uint32_t Base = static_cast<uint32_t>(Codes[S].Code) << (kHuffMaxBits - L);
    const uint32_t Span = 1U << (kHuffMaxBits - L);
    const uint16_t Entry = static_cast<uint16_t>(S | (static_cast<uint32_t>(L) << 8));
    if (Span >= 4U) {
      const uint64_t E64 = static_cast<uint64_t>(Entry) * 0x0001000100010001ULL;
      uint16_t* TPtr = DecTable + Base;
      for (uint32_t K = 0U; K < Span; K += 4U) {
        std::memcpy(TPtr + K, &E64, 8U);
      }
    } else {
      for (uint32_t K = 0U; K < Span; ++K) {
        DecTable[Base + K] = Entry;
      }
    }
  }
  const size_t Q = RawLen / 4U;
  size_t LaneRawLen[4] = {Q, Q, Q, RawLen - 3U * Q};
  uint8_t* Out[4] = {Dst, Dst + Q, Dst + 2U * Q, Dst + 3U * Q};
  const uint8_t* P0 = In + Off;
  const uint8_t* const E0End = P0 + LaneCompLen[0];
  const uint8_t* P1 = E0End;
  const uint8_t* const E1End = P1 + LaneCompLen[1];
  const uint8_t* P2 = E1End;
  const uint8_t* const E2End = P2 + LaneCompLen[2];
  const uint8_t* P3 = E2End;
  const uint8_t* const E3End = P3 + LaneCompLen[3];
  uint64_t B0 = 0ULL, B1 = 0ULL, B2 = 0ULL, B3 = 0ULL;
  uint32_t C0 = 0U, C1 = 0U, C2 = 0U, C3 = 0U;
  // Register-pinned scalar 4-lane MSB-aligned 64-bit 2-symbol decode (Z3 W478):
  // 16 KiB L1-hot DecTable2 packs (SymA | SymB<<8 | TotalBits<<16 | Count<<24)
  // so common <=6-bit FEX IR symbols decode 2 bytes per lookup with zero KeepMask!
  uint8_t* const LaneStart[4] = {Dst, Dst + Q, Dst + 2U * Q, Dst + 3U * Q};
  uint8_t* O0 = LaneStart[0];
  uint8_t* O1 = LaneStart[1];
  uint8_t* O2 = LaneStart[2];
  uint8_t* O3 = LaneStart[3];
  auto RefillOne = [](uint64_t& B, uint32_t& C, const uint8_t*& P, const uint8_t* E) noexcept {
    if (C <= 56U && static_cast<size_t>(E - P) >= 8U) {
      const uint32_t AddBytes = (64U - C) >> 3;
      B |= ReadBE64(P) >> C;
      P += AddBytes;
      C += AddBytes << 3;
    }
  };
  RefillOne(B0, C0, P0, E0End);
  RefillOne(B1, C1, P1, E1End);
  RefillOne(B2, C2, P2, E2End);
  RefillOne(B3, C3, P3, E3End);
  if (Q >= 8U && NumSyms > 1U &&
      LaneCompLen[0] >= 8U && LaneCompLen[1] >= 8U &&
      LaneCompLen[2] >= 8U && LaneCompLen[3] >= 8U) {
    thread_local uint32_t DecTable2[kHuffTableSize];
    for (uint32_t Idx = 0U; Idx < kHuffTableSize; ++Idx) {
      const uint16_t TA = DecTable[Idx];
      const uint32_t LA = static_cast<uint32_t>(TA >> 8);
      const uint32_t SA = static_cast<uint32_t>(TA & 0xFFU);
      if (LA > 0U && LA <= 6U) {
        const uint32_t Rem = (Idx << LA) & (kHuffTableSize - 1U);
        const uint16_t TB = DecTable[Rem];
        const uint32_t LB = static_cast<uint32_t>(TB >> 8);
        if (LB > 0U && LA + LB <= kHuffMaxBits) {
          const uint32_t SB = static_cast<uint32_t>(TB & 0xFFU);
          DecTable2[Idx] = SA | (SB << 8) | ((LA + LB) << 16) | (2U << 24);
          continue;
        }
      }
      DecTable2[Idx] = SA | (LA << 16) | (1U << 24);
    }
    uint8_t* const O0Safe = LaneStart[0] + Q - 8U;
    uint8_t* const O1Safe = LaneStart[1] + Q - 8U;
    uint8_t* const O2Safe = LaneStart[2] + Q - 8U;
    uint8_t* const O3Safe = LaneStart[3] + Q - 8U;
    const uint8_t* const E0Safe = E0End - 8U;
    const uint8_t* const E1Safe = E1End - 8U;
    const uint8_t* const E2Safe = E2End - 8U;
    const uint8_t* const E3Safe = E3End - 8U;
    auto Step2 = [](uint64_t& B, uint32_t& C, uint8_t*& O, const uint32_t* T2) noexcept {
      const uint32_t E = T2[B >> 52];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      std::memcpy(O, &E, 2U);
#else
      O[0] = static_cast<uint8_t>(E);
      O[1] = static_cast<uint8_t>(E >> 8);
#endif
      O += (E >> 24);
      const uint32_t N = (E >> 16) & 0xFFU;
      B <<= N;
      C -= N;
    };
    while (O0 <= O0Safe && O1 <= O1Safe && O2 <= O2Safe && O3 <= O3Safe &&
           P0 <= E0Safe && P1 <= E1Safe && P2 <= E2Safe && P3 <= E3Safe) {
      if (C0 <= 56U) { const uint32_t A0 = (64U - C0) >> 3; B0 |= ReadBE64(P0) >> C0; P0 += A0; C0 += A0 << 3; }
      if (C1 <= 56U) { const uint32_t A1 = (64U - C1) >> 3; B1 |= ReadBE64(P1) >> C1; P1 += A1; C1 += A1 << 3; }
      if (C2 <= 56U) { const uint32_t A2 = (64U - C2) >> 3; B2 |= ReadBE64(P2) >> C2; P2 += A2; C2 += A2 << 3; }
      if (C3 <= 56U) { const uint32_t A3 = (64U - C3) >> 3; B3 |= ReadBE64(P3) >> C3; P3 += A3; C3 += A3 << 3; }
      Step2(B0, C0, O0, DecTable2);
      Step2(B1, C1, O1, DecTable2);
      Step2(B2, C2, O2, DecTable2);
      Step2(B3, C3, O3, DecTable2);
      if (C0 < 48U) { RefillOne(B0, C0, P0, E0End); if (C0 < 48U) { break; } }
      if (C1 < 48U) { RefillOne(B1, C1, P1, E1End); if (C1 < 48U) { break; } }
      if (C2 < 48U) { RefillOne(B2, C2, P2, E2End); if (C2 < 48U) { break; } }
      if (C3 < 48U) { RefillOne(B3, C3, P3, E3End); if (C3 < 48U) { break; } }
      Step2(B0, C0, O0, DecTable2);
      Step2(B1, C1, O1, DecTable2);
      Step2(B2, C2, O2, DecTable2);
      Step2(B3, C3, O3, DecTable2);
      Step2(B0, C0, O0, DecTable2);
      Step2(B1, C1, O1, DecTable2);
      Step2(B2, C2, O2, DecTable2);
      Step2(B3, C3, O3, DecTable2);
      Step2(B0, C0, O0, DecTable2);
      Step2(B1, C1, O1, DecTable2);
      Step2(B2, C2, O2, DecTable2);
      Step2(B3, C3, O3, DecTable2);
    }
  }
  const size_t LanePos[4] = {
    static_cast<size_t>(O0 - LaneStart[0]),
    static_cast<size_t>(O1 - LaneStart[1]),
    static_cast<size_t>(O2 - LaneStart[2]),
    static_cast<size_t>(O3 - LaneStart[3]),
  };
  const uint8_t* Ptr[4] = {P0, P1, P2, P3};
  const uint8_t* End[4] = {E0End, E1End, E2End, E3End};
  uint64_t BitBuf[4] = {
    (C0 > 0U) ? (B0 >> (64U - C0)) : 0ULL,
    (C1 > 0U) ? (B1 >> (64U - C1)) : 0ULL,
    (C2 > 0U) ? (B2 >> (64U - C2)) : 0ULL,
    (C3 > 0U) ? (B3 >> (64U - C3)) : 0ULL,
  };
  uint32_t BitCnt[4] = {C0, C1, C2, C3};
  // Exact per-lane tail validation (bounds + trailing pad bits == 0).
  for (int L = 0; L < 4; ++L) {
    size_t LP = LanePos[L];
    while (LP < LaneRawLen[L]) {
      while (BitCnt[L] <= 56U && Ptr[L] < End[L]) {
        BitBuf[L] = (BitBuf[L] << 8) | static_cast<uint64_t>(*Ptr[L]++);
        BitCnt[L] += 8U;
      }
      if (BitCnt[L] == 0U) { return false; }
      const uint32_t Peek = (BitCnt[L] >= kHuffMaxBits)
          ? static_cast<uint32_t>((BitBuf[L] >> (BitCnt[L] - kHuffMaxBits)) & (kHuffTableSize - 1U))
          : static_cast<uint32_t>((BitBuf[L] << (kHuffMaxBits - BitCnt[L])) & (kHuffTableSize - 1U));
      const uint16_t E = DecTable[Peek];
      const uint32_t Len = static_cast<uint32_t>(E >> 8);
      if (Len == 0U || Len > BitCnt[L]) { return false; }
      Out[L][LP++] = static_cast<uint8_t>(E & 0xFFU);
      BitCnt[L] -= Len;
    }
    if (Ptr[L] != End[L] || BitCnt[L] >= 8U) { return false; }
    if (BitCnt[L] > 0U && (BitBuf[L] & ((1ULL << BitCnt[L]) - 1ULL)) != 0ULL) {
      return false;
    }
  }
  return true;
}
} // namespace

uint32_t ColdProbeFallbackReuseSession::AcquireGuestBlob(const uint8_t* Ptr, size_t Len, uint64_t Hash) {
  if (!Ptr || Len == 0U || Len > std::numeric_limits<uint32_t>::max()) {
    return kInvalidSlotIdx;
  }
  for (uint32_t I = 0U; I < static_cast<uint32_t>(GuestBlobPool_.size()); ++I) {
    auto& E = GuestBlobPool_[I];
    if (E.RefCount > 0U && E.Hash == Hash && E.Len == Len &&
        std::memcmp(E.Bytes.get(), Ptr, Len) == 0) {
      ++E.RefCount;
      return I;
    }
  }
  uint32_t Idx = kInvalidSlotIdx;
  if (!GuestBlobFree_.empty()) {
    Idx = GuestBlobFree_.back();
    GuestBlobFree_.pop_back();
  } else {
    Idx = static_cast<uint32_t>(GuestBlobPool_.size());
    GuestBlobPool_.emplace_back();
  }
  auto& E = GuestBlobPool_[Idx];
  E.Hash = Hash;
  E.Len = static_cast<uint32_t>(Len);
  E.RefCount = 1U;
  E.Bytes.reset(new uint8_t[Len]);
  std::memcpy(E.Bytes.get(), Ptr, Len);
  GuestBlobPoolBytes_ += Len;
  TotalStorageBytes_ += Len;
  return Idx;
}

void ColdProbeFallbackReuseSession::ReleaseGuestBlob(uint32_t& Idx) noexcept {
  if (Idx == kInvalidSlotIdx || Idx >= GuestBlobPool_.size()) {
    Idx = kInvalidSlotIdx;
    return;
  }
  auto& E = GuestBlobPool_[Idx];
  if (E.RefCount > 0U) {
    --E.RefCount;
    if (E.RefCount == 0U) {
      const size_t Freed = static_cast<size_t>(E.Len);
      E.Bytes.reset();
      E.Hash = 0ULL;
      E.Len = 0U;
      GuestBlobPoolBytes_ = (GuestBlobPoolBytes_ >= Freed) ? (GuestBlobPoolBytes_ - Freed) : 0U;
      TotalStorageBytes_ = (TotalStorageBytes_ >= Freed) ? (TotalStorageBytes_ - Freed) : 0U;
      GuestBlobFree_.push_back(Idx);
    }
  }
  Idx = kInvalidSlotIdx;
}

void ColdProbeFallbackReuseSession::ReleaseImportSlab(uint32_t& Idx) noexcept {
  if (Idx == kInvalidSlotIdx || Idx >= ImportSlabs_.size()) {
    Idx = kInvalidSlotIdx;
    return;
  }
  auto& SL = ImportSlabs_[Idx];
  if (SL.RefCount > 0U && --SL.RefCount == 0U) {
    ImportSlabBytes_ = (ImportSlabBytes_ >= SL.Bytes) ? (ImportSlabBytes_ - SL.Bytes) : 0U;
    SL.Buf.reset();
    SL.Bytes = 0U;
    ImportSlabFree_.push_back(Idx);
  }
  Idx = kInvalidSlotIdx;
}

const uint8_t* ColdProbeFallbackReuseSession::SlotP1Ptr(const SlotNode& N) const noexcept {
  if (N.P1PoolIdx != kInvalidSlotIdx && N.P1PoolIdx < GuestBlobPool_.size()) {
    return GuestBlobPool_[N.P1PoolIdx].Bytes.get();
  }
  return N.Data.Snapshot.GuestBytesPtr();
}

const uint8_t* ColdProbeFallbackReuseSession::SlotP2Ptr(const SlotNode& N) const noexcept {
  if (N.P2PoolIdx != kInvalidSlotIdx && N.P2PoolIdx < GuestBlobPool_.size()) {
    return GuestBlobPool_[N.P2PoolIdx].Bytes.get();
  }
  return N.Data.Snapshot.Page2BytesPtr();
}

DiffPCCollisionAudit ColdProbeFallbackReuseSession::GetDiffPCCollisionAudit() const {
  DiffPCCollisionAudit A {};
  A.DiffPCProbes = SessionStats_.DiffPCProbes;
  A.PageCrossRejects = SessionStats_.DiffPCPageCrossRejects;
  A.RebindDeclines = SessionStats_.DiffPCRejects;
  A.PrefixIndexSize = Prefix4Index_.size();
  std::vector<uint32_t> P4s;
  std::vector<uint64_t> HBefore;
  std::vector<uint64_t> HAfter;
  P4s.reserve(ActiveCount_);
  HBefore.reserve(ActiveCount_);
  HAfter.reserve(ActiveCount_);
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    const auto& N = Slots_[Idx];
    if (!N.Active || !(N.PCRebindable || N.PCRebindablePIE) || N.EntryByteLen == 0U) {
      continue;
    }
    if (N.PrefixTier < 4U) {
      ++A.TierCounts[N.PrefixTier];
    }
    if (N.PrefixTier >= 1U) {
      P4s.push_back(N.Prefix4Bytes);
      HAfter.push_back(N.Prefix4Hash);
      // Reconstruct the exact pre-W474 hash (without EntryPC & 4095ULL for HasPage2).
      auto KNoOff = N.Data.Key;
      KNoOff.HasPage2 = false;
      const uint64_t BaseH = ComputeTierPrefixModeHash(N.PrefixTier, N.RawPrefixHash, KNoOff);
      HBefore.push_back(N.Data.Key.HasPage2 ? (BaseH ^ 0x9E3779B97F4A7C15ULL) : BaseH);
    }
  }
  auto Summarize = [](std::vector<uint32_t>& V, uint32_t& TopKey, size_t& TopCnt) {
    if (V.empty()) { return; }
    std::sort(V.begin(), V.end());
    size_t Run = 1U;
    TopKey = V[0]; TopCnt = 1U;
    for (size_t I = 1U; I < V.size(); ++I) {
      if (V[I] == V[I - 1U]) {
        ++Run;
      } else {
        if (Run > TopCnt) { TopCnt = Run; TopKey = V[I - 1U]; }
        Run = 1U;
      }
    }
    if (Run > TopCnt) { TopCnt = Run; TopKey = V.back(); }
  };
  auto SummarizeU64 = [](std::vector<uint64_t>& V, size_t& OutMax, double& OutAvg) {
    if (V.empty()) { OutMax = 0U; OutAvg = 0.0; return; }
    std::sort(V.begin(), V.end());
    size_t Distinct = 1U, Run = 1U, MaxR = 1U;
    for (size_t I = 1U; I < V.size(); ++I) {
      if (V[I] == V[I - 1U]) {
        ++Run;
      } else {
        if (Run > MaxR) { MaxR = Run; }
        ++Distinct;
        Run = 1U;
      }
    }
    if (Run > MaxR) { MaxR = Run; }
    OutMax = MaxR;
    OutAvg = static_cast<double>(V.size()) / static_cast<double>(Distinct);
  };
  Summarize(P4s, A.TopPrefix4, A.TopPrefix4Count);
  SummarizeU64(HBefore, A.MaxBucketBefore, A.AvgBucketBefore);
  SummarizeU64(HAfter, A.MaxBucketAfter, A.AvgBucketAfter);
  return A;
}

void ColdProbeFallbackReuseSession::GetStorageBreakdown(size_t& OutGuestBytes,
                                                        size_t& OutIRRawBytes,
                                                        size_t& OutIRStoredBytes,
                                                        size_t& OutLZCount) const noexcept {
  OutGuestBytes = GuestBlobPoolBytes_;
  OutIRRawBytes = 0U;
  OutIRStoredBytes = 0U;
  OutLZCount = 0U;
  for (const auto& N : Slots_) {
    if (!N.Active) { continue; }
    const auto& S = N.Data.Snapshot;
    const size_t UnpooledG =
        ((N.P1PoolIdx == kInvalidSlotIdx) ? S.GuestBytesSize : 0U) +
        ((N.P2PoolIdx == kInvalidSlotIdx) ? S.Page2BytesSize : 0U);
    OutGuestBytes += UnpooledG;
    OutIRRawBytes += S.DataSize + S.ListSize;
    OutIRStoredBytes += (S.CompactUsedBytes >= UnpooledG) ? (S.CompactUsedBytes - UnpooledG) : 0U;
    if (N.InMemLZBytes > 0U) { ++OutLZCount; }
  }
}

bool ColdProbeFallbackReuseSession::CompressRawIRIntoScratch(const uint8_t* DataPtr,
                                                             size_t DataSize,
                                                             const uint8_t* ListPtr,
                                                             size_t ListSize,
                                                             size_t& OutCompLen) const noexcept {
  OutCompLen = 0U;
  if (!DataPtr || !ListPtr || DataSize == 0U || ListSize == 0U ||
      DataSize > std::numeric_limits<size_t>::max() - ListSize) {
    return false;
  }
  const size_t RawLen = DataSize + ListSize;
  const size_t WorstLen = sizeof(uint64_t) + RawLen + (RawLen / 128U) + 16U;
  if (RawLen > InMemLZRawScratchCap_) {
    InMemLZRawScratch_.reset(new uint8_t[RawLen]);
    InMemLZRawScratchCap_ = RawLen;
  }
  if (WorstLen > InMemLZCompScratchCap_) {
    InMemLZCompScratch_.reset(new uint8_t[WorstLen]);
    InMemLZCompScratchCap_ = WorstLen;
  }
  std::memcpy(InMemLZRawScratch_.get(), DataPtr, DataSize);
  std::memcpy(InMemLZRawScratch_.get() + DataSize, ListPtr, ListSize);
  OutCompLen = CompressLZ77Raw(InMemLZRawScratch_.get(), RawLen, InMemLZCompScratch_.get());
  return OutCompLen > sizeof(uint64_t) && OutCompLen <= std::numeric_limits<uint32_t>::max();
}

bool ColdProbeFallbackReuseSession::DecompressSlotIRToScratch(
    const SlotNode& Node,
    const uint8_t*& OutData,
    const uint8_t*& OutList) const noexcept {
  OutData = nullptr;
  OutList = nullptr;
  const auto& S = Node.Data.Snapshot;
  if (Node.InMemLZBytes == 0U || !S.CompactStorage ||
      S.DataSize == 0U || S.ListSize == 0U ||
      S.DataSize > std::numeric_limits<size_t>::max() - S.ListSize) {
    return false;
  }
  const size_t CompOff = S.DataOffset;
  if (CompOff > S.CompactUsedBytes ||
      Node.InMemLZBytes > S.CompactUsedBytes - CompOff ||
      Node.InMemLZBytes < sizeof(uint64_t)) {
    return false;
  }
  const size_t RawLen = S.DataSize + S.ListSize;
  const uint8_t* CompPtr = S.CompactStorage.get() + CompOff;
  uint64_t StoredRawLen = 0ULL;
  std::memcpy(&StoredRawLen, CompPtr, sizeof(StoredRawLen));
  if (StoredRawLen != static_cast<uint64_t>(RawLen)) {
    return false;
  }
  if (RawLen > InMemLZScratchCap_) {
    InMemLZScratch_.reset(new uint8_t[RawLen]);
    InMemLZScratchCap_ = RawLen;
  }
  if (!DecompressLZ77Raw(CompPtr, Node.InMemLZBytes, RawLen, InMemLZScratch_.get())) {
    return false;
  }
  OutData = InMemLZScratch_.get();
  OutList = InMemLZScratch_.get() + S.DataSize;
  return true;
}

void ColdProbeFallbackReuseSession::SetHotDecodedCapacity(size_t MaxEntries) {
  for (const auto& HS : HotSlots_) {
    if (HS.OwnerSlotIdx != kInvalidSlotIdx && HS.OwnerSlotIdx < Slots_.size()) {
      Slots_[HS.OwnerSlotIdx].HotIdx = kInvalidSlotIdx;
    }
  }
  HotSlots_.clear();
  HotHead_ = kInvalidSlotIdx;
  HotTail_ = kInvalidSlotIdx;
  HotFree_ = kInvalidSlotIdx;
  HotActiveCount_ = 0U;
  HotBytes_ = 0U;
  HotHits_ = 0U;
  HotMisses_ = 0U;
  HotDecodedCap_ = MaxEntries;
  if (MaxEntries > 0U) {
    HotSlots_.resize(MaxEntries);
    for (uint32_t I = 0U; I < static_cast<uint32_t>(MaxEntries); ++I) {
      HotSlots_[I].Next = (I + 1U < static_cast<uint32_t>(MaxEntries)) ? (I + 1U) : kInvalidSlotIdx;
    }
    HotFree_ = 0U;
  }
}

void ColdProbeFallbackReuseSession::EvictHotForSlot(uint32_t SlotIdx) noexcept {
  if (SlotIdx >= Slots_.size()) { return; }
  const uint32_t HIdx = Slots_[SlotIdx].HotIdx;
  Slots_[SlotIdx].HotIdx = kInvalidSlotIdx;
  if (HIdx == kInvalidSlotIdx || HIdx >= HotSlots_.size()) { return; }
  auto& HS = HotSlots_[HIdx];
  if (HS.OwnerSlotIdx != SlotIdx) { return; }
  if (HS.Prev != kInvalidSlotIdx) { HotSlots_[HS.Prev].Next = HS.Next; } else { HotHead_ = HS.Next; }
  if (HS.Next != kInvalidSlotIdx) { HotSlots_[HS.Next].Prev = HS.Prev; } else { HotTail_ = HS.Prev; }
  const size_t Freed = HS.DataSize + HS.ListSize;
  HotBytes_ = (HotBytes_ >= Freed) ? (HotBytes_ - Freed) : 0U;
  if (HotActiveCount_ > 0U) { --HotActiveCount_; }
  HS.OwnerSlotIdx = kInvalidSlotIdx;
  HS.DataSize = 0U;
  HS.ListSize = 0U;
  HS.Prev = kInvalidSlotIdx;
  HS.Next = HotFree_;
  HotFree_ = HIdx;
}

void ColdProbeFallbackReuseSession::HotMoveToFront(uint32_t HIdx) const noexcept {
  if (HIdx == HotHead_ || HIdx == kInvalidSlotIdx || HIdx >= HotSlots_.size()) { return; }
  auto& HS = HotSlots_[HIdx];
  if (HS.Prev != kInvalidSlotIdx) { HotSlots_[HS.Prev].Next = HS.Next; }
  if (HS.Next != kInvalidSlotIdx) { HotSlots_[HS.Next].Prev = HS.Prev; } else { HotTail_ = HS.Prev; }
  HS.Prev = kInvalidSlotIdx;
  HS.Next = HotHead_;
  if (HotHead_ != kInvalidSlotIdx) { HotSlots_[HotHead_].Prev = HIdx; } else { HotTail_ = HIdx; }
  HotHead_ = HIdx;
}

void ColdProbeFallbackReuseSession::HotPromoteDecoded(
    uint32_t SlotIdx, const SlotNode& Node,
    const uint8_t* DataPtr, size_t DataSize,
    const uint8_t* ListPtr, size_t ListSize) const noexcept {
  if (HotDecodedCap_ == 0U || HotSlots_.empty() || !DataPtr || !ListPtr ||
      DataSize == 0U || ListSize == 0U) {
    return;
  }
  uint32_t HIdx = kInvalidSlotIdx;
  if (HotFree_ != kInvalidSlotIdx) {
    HIdx = HotFree_;
    HotFree_ = HotSlots_[HIdx].Next;
    HotSlots_[HIdx].Prev = kInvalidSlotIdx;
    HotSlots_[HIdx].Next = HotHead_;
    if (HotHead_ != kInvalidSlotIdx) { HotSlots_[HotHead_].Prev = HIdx; } else { HotTail_ = HIdx; }
    HotHead_ = HIdx;
    ++HotActiveCount_;
  } else if (HotTail_ != kInvalidSlotIdx) {
    HIdx = HotTail_;
    const uint32_t OldOwner = HotSlots_[HIdx].OwnerSlotIdx;
    if (OldOwner != kInvalidSlotIdx && OldOwner < Slots_.size() && Slots_[OldOwner].HotIdx == HIdx) {
      Slots_[OldOwner].HotIdx = kInvalidSlotIdx;
    }
    const size_t OldUsed = HotSlots_[HIdx].DataSize + HotSlots_[HIdx].ListSize;
    HotBytes_ = (HotBytes_ >= OldUsed) ? (HotBytes_ - OldUsed) : 0U;
    HotMoveToFront(HIdx);
  } else {
    return;
  }
  auto& HS = HotSlots_[HIdx];
  if (!EnsureAlignedCapacity(HS.Data, HS.DataCap, DataSize) ||
      !EnsureAlignedCapacity(HS.ListData, HS.ListCap, ListSize)) {
    // Roll back into free list cleanly.
    if (HS.Prev != kInvalidSlotIdx) { HotSlots_[HS.Prev].Next = HS.Next; } else { HotHead_ = HS.Next; }
    if (HS.Next != kInvalidSlotIdx) { HotSlots_[HS.Next].Prev = HS.Prev; } else { HotTail_ = HS.Prev; }
    if (HotActiveCount_ > 0U) { --HotActiveCount_; }
    HS.OwnerSlotIdx = kInvalidSlotIdx;
    HS.DataSize = 0U;
    HS.ListSize = 0U;
    HS.Prev = kInvalidSlotIdx;
    HS.Next = HotFree_;
    HotFree_ = HIdx;
    return;
  }
  std::memcpy(HS.Data.get(), DataPtr, DataSize);
  std::memcpy(HS.ListData.get(), ListPtr, ListSize);
  HS.OwnerSlotIdx = SlotIdx;
  HS.DataSize = DataSize;
  HS.ListSize = ListSize;
  HotBytes_ += DataSize + ListSize;
  Node.HotIdx = HIdx;
}

bool ColdProbeFallbackReuseSession::RebindSlotToPCInto(
    uint32_t SlotIdx,
    const SlotNode& Node,
    uint64_t TargetEntryPC,
    const FrontendPCRebindPolicy& Policy,
    CapturedIRListSnapshot& OutRebound,
    RebindSplitAudit* OutAudit) const noexcept {
  if (Node.InMemLZBytes == 0U) {
    const double SavedLookupMs = OutAudit ? OutAudit->LookupMs : 0.0;
    const bool Ok = TryRebindFrontendIRToPCInto(
        Node.Data.Snapshot, Node.Data.Key.EntryPC, TargetEntryPC, Policy, OutRebound, nullptr, OutAudit);
    if (OutAudit) {
      OutAudit->LookupMs = SavedLookupMs;
    }
    return Ok;
  }
  const auto AuditNow = [](bool On) noexcept {
    return On ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
  };
  const auto AuditMs = [](std::chrono::steady_clock::time_point A,
                          std::chrono::steady_clock::time_point B) noexcept -> double {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(B - A).count() / 1e6;
  };
  const auto TReloc0 = AuditNow(OutAudit != nullptr);
  const auto& Source = Node.Data.Snapshot;
  const uint64_t SourceEntryPC = Node.Data.Key.EntryPC;
  const bool AllowInlinedCall =
      (Source.CallSiteInsns != 0U) &&
      Policy.AllowInSpanInlinedCall && Policy.AllowExact64Call &&
      Policy.AllowRipRelativeData &&
      IsCallSiteFullyInVerifiedSpan(Node.Data.Key, Source,
                                    Node.Page1SpanOffset, Node.Page2SpanOffset);
  if ((Source.CallSiteInsns != 0U && !AllowInlinedCall) ||
      Source.DataSize == 0U || Source.ListSize == 0U) {
    return false;
  }
  const uint8_t RequiredBit =
      Policy.AllowSyscall
          ? ((Policy.AllowRipRelativeData && Policy.AllowExact64Call)
                 ? CapturedIRListSnapshot::kRebindMaskPieExact64Syscall
                 : 0U)
          : (!Policy.AllowRipRelativeData && !Policy.AllowExact64Call)
                ? CapturedIRListSnapshot::kRebindMaskStrict
                : (Policy.AllowRipRelativeData && !Policy.AllowExact64Call)
                      ? CapturedIRListSnapshot::kRebindMaskPieRipRel
                      : (Policy.AllowRipRelativeData && Policy.AllowExact64Call)
                            ? CapturedIRListSnapshot::kRebindMaskPieExact64
                            : 0U;
  const bool PreVerified =
      !AllowInlinedCall &&
      (RequiredBit != 0U) &&
      (Source.ProvenRebindSourcePC == SourceEntryPC) &&
      ((Source.ProvenRebindPolicyMask & RequiredBit) != 0U);
  if (!AllowInlinedCall && RequiredBit != 0U && !PreVerified) {
    return false; // O(1) policy reject without decompressing!
  }
  uint64_t NewBoundaryPC = 0ULL;
  if (Source.ExactExceptionBoundaryPC != 0ULL) {
    if (Source.ExactExceptionBoundaryPC < SourceEntryPC) {
      return false;
    }
    const uint64_t RelBoundary = Source.ExactExceptionBoundaryPC - SourceEntryPC;
    if (RelBoundary > std::numeric_limits<uint64_t>::max() - TargetEntryPC) {
      return false;
    }
    NewBoundaryPC = TargetEntryPC + RelBoundary;
  }
  uint64_t NewCallTarget = 0ULL;
  if (Policy.AllowExact64Call && Source.CallSiteTarget != 0ULL) {
    if (Source.CallSiteTarget >= SourceEntryPC) {
      const uint64_t Rel = Source.CallSiteTarget - SourceEntryPC;
      if (Rel > std::numeric_limits<uint64_t>::max() - TargetEntryPC) {
        return false;
      }
      NewCallTarget = TargetEntryPC + Rel;
    } else {
      const uint64_t Rel = SourceEntryPC - Source.CallSiteTarget;
      if (Rel > TargetEntryPC) {
        return false;
      }
      NewCallTarget = TargetEntryPC - Rel;
    }
  }
  const auto TCopy0 = AuditNow(OutAudit != nullptr);
  if (OutAudit) {
    OutAudit->RelocMs += AuditMs(TReloc0, TCopy0);
  }
  if (!EnsureAlignedCapacity(OutRebound.Data, OutRebound.DataCapacity, Source.DataSize) ||
      !EnsureAlignedCapacity(OutRebound.ListData, OutRebound.ListCapacity, Source.ListSize)) {
    return false;
  }
  // O(1) bounded HotTier decoded LRU fast-path (skips LZ77 decode — Z3 W460).
  bool HotHit = false;
  if (HotDecodedCap_ > 0U && Node.HotIdx != kInvalidSlotIdx && Node.HotIdx < HotSlots_.size()) {
    const auto& HS = HotSlots_[Node.HotIdx];
    if (HS.OwnerSlotIdx == SlotIdx &&
        HS.DataSize == Source.DataSize && HS.ListSize == Source.ListSize &&
        HS.Data && HS.ListData) {
      std::memcpy(OutRebound.Data.get(), HS.Data.get(), Source.DataSize);
      std::memcpy(OutRebound.ListData.get(), HS.ListData.get(), Source.ListSize);
      HotMoveToFront(Node.HotIdx);
      ++HotHits_;
      HotHit = true;
    }
  }
  if (!HotHit) {
    // Zero-scratch split-buffer LZ77 decompress straight into OutRebound (Z3 W458).
    const size_t CompOff = Source.DataOffset;
    if (Node.InMemLZBytes == 0U || !Source.CompactStorage ||
        CompOff > Source.CompactUsedBytes ||
        Node.InMemLZBytes > Source.CompactUsedBytes - CompOff ||
        Node.InMemLZBytes < sizeof(uint64_t) ||
        Source.DataSize > std::numeric_limits<size_t>::max() - Source.ListSize) {
      return false;
    }
    const uint8_t* CompPtr = Source.CompactStorage.get() + CompOff;
    uint64_t StoredRawLen = 0ULL;
    std::memcpy(&StoredRawLen, CompPtr, sizeof(StoredRawLen));
    if (StoredRawLen != static_cast<uint64_t>(Source.DataSize + Source.ListSize)) {
      return false;
    }
    if (!DecompressLZ77ToSplitRaw(CompPtr, Node.InMemLZBytes,
                                  OutRebound.Data.get(), Source.DataSize,
                                  OutRebound.ListData.get(), Source.ListSize)) {
      return false;
    }
    if (HotDecodedCap_ > 0U) {
      ++HotMisses_;
      HotPromoteDecoded(SlotIdx, Node,
                        OutRebound.Data.get(), Source.DataSize,
                        OutRebound.ListData.get(), Source.ListSize);
    }
  }
  const auto TChk0 = AuditNow(OutAudit != nullptr);
  if (OutAudit) {
    OutAudit->CopyMs += AuditMs(TCopy0, TChk0);
  }
  if (!PreVerified) {
    FEXCore::IR::IRListView CheckView(
        OutRebound.Data.get(), OutRebound.ListData.get(), Source.DataSize, Source.ListSize);
    if (!AnalyzeFrontendPCRebindabilityWithPolicy(CheckView, SourceEntryPC, Policy).Rebindable) {
      return false;
    }
  }
  const auto TFin0 = AuditNow(OutAudit != nullptr);
  if (OutAudit) {
    OutAudit->RelocMs += AuditMs(TChk0, TFin0);
  }
  if (OutRebound.CompactStorage) {
    OutRebound.CompactStorage.reset();
  }
  OutRebound.SlabBase = nullptr;
  OutRebound.CompactCapacity = 0U;
  OutRebound.CompactUsedBytes = 0U;
  OutRebound.GuestBytesSize = 0U;
  OutRebound.Page2BytesSize = 0U;
  OutRebound.DataOffset = 0U;
  OutRebound.ListOffset = 0U;
  OutRebound.DataSize = Source.DataSize;
  OutRebound.ListSize = Source.ListSize;
  OutRebound.WasPostRA = Source.WasPostRA;
  OutRebound.DecodedInstructions = Source.DecodedInstructions;
  OutRebound.DecodedBytes = Source.DecodedBytes;
  OutRebound.ExactExceptionBoundaryPC = NewBoundaryPC;
  OutRebound.PageAuthFlags = Source.PageAuthFlags;
  OutRebound.HasTrailingPartialInsn = Source.HasTrailingPartialInsn;
  OutRebound.CodePageEpoch = Source.CodePageEpoch;
  OutRebound.SessionId = Source.SessionId;
  OutRebound.VerifiedSnapshotReads = Source.VerifiedSnapshotReads;
  OutRebound.VerifiedMarkerCount = Source.VerifiedMarkerCount;
  OutRebound.MultiblockClosed = Source.MultiblockClosed;
  OutRebound.ProducerMaxInstructions = Source.ProducerMaxInstructions;
  OutRebound.CallSiteInsns = Source.CallSiteInsns;
  OutRebound.CallSiteBytes = Source.CallSiteBytes;
  OutRebound.CallSiteTarget = NewCallTarget;
  OutRebound.SnapshotMarkerFlags = Source.SnapshotMarkerFlags;
  OutRebound.ProvenRebindPolicyMask = Source.ProvenRebindPolicyMask;
  OutRebound.ProvenRebindSourcePC = (Source.ProvenRebindPolicyMask != 0U) ? TargetEntryPC : 0ULL;
  auto NewView = OutRebound.RestoreIRListView();
  auto* NewHdr = NewView.GetHeader();
  if (!NewHdr) {
    return false;
  }
  NewHdr->OriginalRIP = TargetEntryPC;
  if (OutAudit) {
    OutAudit->FinalizeMs += AuditMs(TFin0, std::chrono::steady_clock::now());
  }
  return true;
}

bool ColdProbeFallbackReuseSession::ExportBatchCompressedSince(
    uint64_t SinceSeq,
    std::vector<uint8_t>& OutBlob,
    uint64_t* OutMaxSeq) const {
  OutBlob.clear();
  // Compress directly from an uninitialized raw staging buffer (skips both
  // 10MB zero-fill AND the discarded uncompressed Checksum64 pass — Z3 W453).
  if (OutMaxSeq) {
    *OutMaxSeq = SinceSeq;
  }
  if (ActiveCount_ > kMaxPortableBatchEntries) {
    return false;
  }
  size_t SrcLen = 0U;
  uint32_t EntryCount = 0U;
  uint64_t MaxSeq = SinceSeq;
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    const auto& S = N.Data.Snapshot;
    if (!N.Active || N.InsertSeq <= SinceSeq) {
      continue;
    }
    const bool SlotOk = (N.InMemLZBytes == 0U)
        ? (S.IsValid() && S.HasCompactStorage())
        : (S.CompactStorage && S.DataSize > 0U && S.ListSize > 0U);
    if (!SlotOk) {
      return false;
    }
    const size_t EntryBytes =
        sizeof(PortableEntryHeader) + S.GuestBytesSize + S.Page2BytesSize + S.DataSize + S.ListSize;
    if (S.GuestBytesSize > std::numeric_limits<uint32_t>::max() ||
        S.Page2BytesSize > std::numeric_limits<uint32_t>::max() ||
        S.DataSize > std::numeric_limits<uint32_t>::max() ||
        S.ListSize > std::numeric_limits<uint32_t>::max() ||
        EntryBytes > std::numeric_limits<size_t>::max() - SrcLen) {
      return false;
    }
    SrcLen += EntryBytes;
    if (N.InsertSeq > MaxSeq) {
      MaxSeq = N.InsertSeq;
    }
    ++EntryCount;
  }
  std::unique_ptr<uint8_t[]> RawBuf;
  if (SrcLen > 0U) {
    RawBuf.reset(new uint8_t[SrcLen]);
    size_t Off = 0U;
    for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
      const auto& N = Slots_[Idx];
      if (!N.Active || N.InsertSeq <= SinceSeq) {
        continue;
      }
      const auto& K = N.Data.Key;
      const auto& S = N.Data.Snapshot;
      PortableEntryHeader EH {};
      EH.EntryMagic = kPortableEntryMagic;
      EH.Flags = (K.HasPage2 ? kPEFlagHasPage2 : 0U) |
                 (K.BudgetContextSafe ? kPEFlagBudgetContextSafe : 0U) |
                 (K.Compat32 ? kPEFlagCompat32 : 0U) |
                 (K.EnableMultiblock ? kPEFlagEnableMultiblock : 0U) |
                 (K.MultiblockClosed ? kPEFlagMultiblockClosed : 0U) |
                 (K.EnableTailChaining ? kPEFlagEnableTailChaining : 0U) |
                 (K.HoistFastMemHelpers ? kPEFlagHoistFastMemHelpers : 0U) |
                 (K.ElideStraightlineBudgetCheck ? kPEFlagElideStraightlineBudgetCheck : 0U) |
                 (K.InlineExternalTLB ? kPEFlagInlineExternalTLB : 0U) |
                 (K.ReadOnlyMemory ? kPEFlagReadOnlyMemory : 0U) |
                 (K.TrapFlagOrSingleStep ? kPEFlagTrapFlagOrSingleStep : 0U) |
                 (S.WasPostRA ? kPEFlagWasPostRA : 0U) |
                 (S.HasTrailingPartialInsn ? kPEFlagHasTrailingPartialInsn : 0U) |
                 (N.Page1SpanSliced ? kPEFlagPage1SpanSliced : 0U) |
                 (N.Page2SpanSliced ? kPEFlagPage2SpanSliced : 0U);
      EH.GuestArch = K.GuestArch;
      EH.AddressMode = K.AddressMode;
      EH.DispatchMode = K.DispatchMode;
      EH.RegionKind = static_cast<uint8_t>(K.RegionKind);
      EH.MaxInstructions = K.MaxInstructions;
      EH.EntryPC = K.EntryPC;
      EH.BasePC = K.BasePC;
      EH.RegionCodeSize = K.RegionCodeSize;
      EH.DecodedBytes = K.DecodedBytes;
      EH.Page2Base = K.Page2Base;
      EH.Page2Size = K.Page2Size;
      EH.Page1SpanOffset = N.Page1SpanOffset;
      EH.Page1SpanBytes = static_cast<uint32_t>(S.GuestBytesSize);
      EH.Page2SpanOffset = N.Page2SpanOffset;
      EH.Page2SpanBytes = static_cast<uint32_t>(S.Page2BytesSize);
      EH.BudgetMemoryPages = K.BudgetMemoryPages;
      EH.CodePageEpoch = K.CodePageEpoch;
      EH.PageAuthFlags = K.PageAuthFlags;
      EH.SessionId = K.SessionId;
      EH.DecodedInstructions = S.DecodedInstructions;
      EH.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
      EH.VerifiedMarkerCount = S.VerifiedMarkerCount;
      EH.ProducerMaxInstructions = S.ProducerMaxInstructions;
      EH.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
      EH.CallSiteInsns = S.CallSiteInsns;
      EH.CallSiteBytes = S.CallSiteBytes;
      EH.CallSiteTarget = S.CallSiteTarget;
      EH.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
      EH.DataSize = static_cast<uint32_t>(S.DataSize);
      EH.ListSize = static_cast<uint32_t>(S.ListSize);
      if (K.SnapshotLimitDowngradedFrom != 0U) {
        EH.Flags |= kPEFlagDowngraded;
        EH.Reserved = K.SnapshotLimitDowngradedFrom;
      } else {
        EH.Reserved = 0U;
      }
      EH.BytesHash = N.BytesHash;
      EH.Page2BytesHash = N.Page2BytesHash;
      std::memcpy(RawBuf.get() + Off, &EH, sizeof(EH));
      Off += sizeof(EH);
      if (S.GuestBytesSize > 0U) {
        std::memcpy(RawBuf.get() + Off, SlotP1Ptr(N), S.GuestBytesSize);
        Off += S.GuestBytesSize;
      }
      if (S.Page2BytesSize > 0U) {
        std::memcpy(RawBuf.get() + Off, SlotP2Ptr(N), S.Page2BytesSize);
        Off += S.Page2BytesSize;
      }
      if (N.InMemLZBytes > 0U) {
        const uint8_t* SrcD = nullptr;
        const uint8_t* SrcL = nullptr;
        if (!DecompressSlotIRToScratch(N, SrcD, SrcL)) {
          return false;
        }
        std::memcpy(RawBuf.get() + Off, SrcD, S.DataSize);
        Off += S.DataSize;
        std::memcpy(RawBuf.get() + Off, SrcL, S.ListSize);
        Off += S.ListSize;
      } else {
        std::memcpy(RawBuf.get() + Off, S.DataPtr(), S.DataSize);
        Off += S.DataSize;
        std::memcpy(RawBuf.get() + Off, S.ListPtr(), S.ListSize);
        Off += S.ListSize;
      }
    }
  }
  PortableBatchHeader BH {};
  BH.Magic = kPortableBatchMagic;
  BH.Version = kPortableBatchVersion;
  BH.EntryCount = EntryCount;
  const uint8_t* Src = RawBuf.get();
  if (OutMaxSeq) {
    *OutMaxSeq = MaxSeq;
  }

  // Compress into uninitialized scratch (zero 10MB zero-fill), then copy only
  // the compressed payload into OutBlob (Z3 W453).
  const size_t WorstLen = sizeof(uint64_t) + SrcLen + (SrcLen / 128U) + 16U;
  std::unique_ptr<uint8_t[]> CompBuf(new uint8_t[WorstLen]);
  size_t ChosenLen = CompressLZ77Raw(Src, SrcLen, CompBuf.get());
  uint32_t ChosenFlag = kPortableFlagLZ;
  if (ChosenLen >= SrcLen) {
    std::vector<uint8_t> PayloadZS;
    CompressZeroSkip8(Src, SrcLen, PayloadZS);
    if (PayloadZS.size() < ChosenLen) {
      OutBlob.resize(sizeof(PortableBatchHeader) + PayloadZS.size());
      std::memcpy(OutBlob.data() + sizeof(PortableBatchHeader), PayloadZS.data(), PayloadZS.size());
      ChosenLen = PayloadZS.size();
      ChosenFlag = kPortableFlagZeroSkip;
    }
  }
  if (ChosenFlag == kPortableFlagLZ) {
    OutBlob.resize(sizeof(PortableBatchHeader) + ChosenLen);
    std::memcpy(OutBlob.data() + sizeof(PortableBatchHeader), CompBuf.get(), ChosenLen);
  }

  BH.Flags = ChosenFlag;
  BH.TotalBytes = static_cast<uint64_t>(ChosenLen);
  BH.Checksum64 = ColdFrontendReuseCache::HashGuestBytes64(
      OutBlob.data() + sizeof(PortableBatchHeader), ChosenLen);
  std::memcpy(OutBlob.data(), &BH, sizeof(BH));
  return true;
}

bool ColdProbeFallbackReuseSession::ExportBatchBlobPoolSince(
    uint64_t SinceSeq,
    std::vector<uint8_t>& OutBlob,
    uint64_t* OutMaxSeq) const {
  OutBlob.clear();
  if (OutMaxSeq) {
    *OutMaxSeq = SinceSeq;
  }
  if (ActiveCount_ > kMaxPortableBatchEntries) {
    return false;
  }
  struct WireBlobRef {
    const uint8_t* Ptr {nullptr};
    uint32_t Len {0};
    uint64_t Hash {0};
  };
  std::vector<WireBlobRef> WireBlobs;
  ExportPoolToWireScratch_.assign(GuestBlobPool_.size(), kInvalidSlotIdx);
  auto& PoolToWire = ExportPoolToWireScratch_;
  std::vector<uint32_t> RawBlobHT;
  auto RawBlobHTInsert = [&](uint32_t Id, uint64_t Hash) {
    if (RawBlobHT.empty() || (WireBlobs.size() * 2U > RawBlobHT.size())) {
      size_t NewSz = RawBlobHT.empty() ? 256U : (RawBlobHT.size() * 2U);
      while (NewSz < WireBlobs.size() * 2U) { NewSz *= 2U; }
      RawBlobHT.assign(NewSz, kInvalidSlotIdx);
      const size_t Mask = NewSz - 1U;
      for (uint32_t B = 0U; B < static_cast<uint32_t>(WireBlobs.size()); ++B) {
        size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(WireBlobs[B].Hash)) & Mask;
        while (RawBlobHT[Pos] != kInvalidSlotIdx) { Pos = (Pos + 1U) & Mask; }
        RawBlobHT[Pos] = B;
      }
      return;
    }
    const size_t Mask = RawBlobHT.size() - 1U;
    size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Hash)) & Mask;
    while (RawBlobHT[Pos] != kInvalidSlotIdx) { Pos = (Pos + 1U) & Mask; }
    RawBlobHT[Pos] = Id;
  };
  auto InternBlob = [&](uint32_t PoolIdx, const uint8_t* Ptr, size_t Len, uint64_t Hash) -> uint32_t {
    if (!Ptr || Len == 0U) {
      return kInvalidSlotIdx;
    }
    if (PoolIdx != kInvalidSlotIdx && PoolIdx < PoolToWire.size()) {
      if (PoolToWire[PoolIdx] != kInvalidSlotIdx) {
        return PoolToWire[PoolIdx];
      }
      const uint32_t Id = static_cast<uint32_t>(WireBlobs.size());
      PoolToWire[PoolIdx] = Id;
      WireBlobs.push_back({Ptr, static_cast<uint32_t>(Len), Hash});
      if (!RawBlobHT.empty()) { RawBlobHTInsert(Id, Hash); }
      return Id;
    }
    // O(1) dedup for unpooled raw-producer slots (Z3 W476).
    if (RawBlobHT.empty()) {
      size_t NewSz = 256U;
      while (NewSz < (WireBlobs.size() + 1U) * 2U) { NewSz *= 2U; }
      RawBlobHT.assign(NewSz, kInvalidSlotIdx);
      const size_t Mask = NewSz - 1U;
      for (uint32_t B = 0U; B < static_cast<uint32_t>(WireBlobs.size()); ++B) {
        size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(WireBlobs[B].Hash)) & Mask;
        while (RawBlobHT[Pos] != kInvalidSlotIdx) { Pos = (Pos + 1U) & Mask; }
        RawBlobHT[Pos] = B;
      }
    }
    const size_t Mask = RawBlobHT.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Hash)) & Mask;
         RawBlobHT[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t B = RawBlobHT[Pos];
      if (WireBlobs[B].Hash == Hash && WireBlobs[B].Len == Len &&
          std::memcmp(WireBlobs[B].Ptr, Ptr, Len) == 0) {
        return B;
      }
    }
    const uint32_t Id = static_cast<uint32_t>(WireBlobs.size());
    WireBlobs.push_back({Ptr, static_cast<uint32_t>(Len), Hash});
    RawBlobHTInsert(Id, Hash);
    return Id;
  };
  struct PendingEntryRef {
    uint32_t SlotIdx {0};
    uint32_t P1Id {kInvalidSlotIdx};
    uint32_t P2Id {kInvalidSlotIdx};
    uint32_t IRWireLen {0};
    uint8_t IRIsLZ {0};
  };
  std::vector<PendingEntryRef> Entries;
  Entries.reserve(ActiveCount_);
  size_t EntryPayloadBytes = 0U;
  uint64_t MaxSeq = SinceSeq;
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    const auto& S = N.Data.Snapshot;
    if (!N.Active || N.InsertSeq <= SinceSeq) {
      continue;
    }
    const bool SlotOk = (N.InMemLZBytes == 0U)
        ? (S.IsValid() && S.HasCompactStorage())
        : (S.CompactStorage && S.DataSize > 0U && S.ListSize > 0U);
    if (!SlotOk ||
        S.GuestBytesSize > std::numeric_limits<uint32_t>::max() ||
        S.Page2BytesSize > std::numeric_limits<uint32_t>::max() ||
        S.DataSize > std::numeric_limits<uint32_t>::max() ||
        S.ListSize > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    const uint32_t P1Id = InternBlob(N.P1PoolIdx, SlotP1Ptr(N), S.GuestBytesSize, N.BytesHash);
    const uint32_t P2Id = InternBlob(N.P2PoolIdx, SlotP2Ptr(N), S.Page2BytesSize, N.Page2BytesHash);
    const uint8_t IsLZ = (N.InMemLZBytes > 0U) ? 1U : 0U;
    const uint32_t IRWireLen = IsLZ ? N.InMemLZBytes : static_cast<uint32_t>(S.DataSize + S.ListSize);
    EntryPayloadBytes += sizeof(PortableEntryHeader) + 16U + IRWireLen;
    Entries.push_back({Idx, P1Id, P2Id, IRWireLen, IsLZ});
    if (N.InsertSeq > MaxSeq) {
      MaxSeq = N.InsertSeq;
    }
  }
  size_t BlobTableBytes = sizeof(uint32_t);
  for (const auto& WB : WireBlobs) {
    BlobTableBytes += sizeof(uint32_t) + sizeof(uint64_t) + WB.Len;
  }
  const size_t TotalPayload = BlobTableBytes + EntryPayloadBytes;
  OutBlob.resize(sizeof(PortableBatchHeader) + TotalPayload);
  uint8_t* OutPtr = OutBlob.data() + sizeof(PortableBatchHeader);

  const uint32_t BlobCount = static_cast<uint32_t>(WireBlobs.size());
  std::memcpy(OutPtr, &BlobCount, sizeof(BlobCount));
  OutPtr += sizeof(BlobCount);
  for (const auto& WB : WireBlobs) {
    std::memcpy(OutPtr, &WB.Len, sizeof(WB.Len));
    OutPtr += sizeof(WB.Len);
    std::memcpy(OutPtr, &WB.Hash, sizeof(WB.Hash));
    OutPtr += sizeof(WB.Hash);
    std::memcpy(OutPtr, WB.Ptr, WB.Len);
    OutPtr += WB.Len;
  }
  for (const auto& ER : Entries) {
    const auto& N = Slots_[ER.SlotIdx];
    const auto& K = N.Data.Key;
    const auto& S = N.Data.Snapshot;
    PortableEntryHeader EH {};
    EH.EntryMagic = kPortableEntryMagic;
    EH.Flags = (K.HasPage2 ? kPEFlagHasPage2 : 0U) |
               (K.BudgetContextSafe ? kPEFlagBudgetContextSafe : 0U) |
               (K.Compat32 ? kPEFlagCompat32 : 0U) |
               (K.EnableMultiblock ? kPEFlagEnableMultiblock : 0U) |
               (K.MultiblockClosed ? kPEFlagMultiblockClosed : 0U) |
               (K.EnableTailChaining ? kPEFlagEnableTailChaining : 0U) |
               (K.HoistFastMemHelpers ? kPEFlagHoistFastMemHelpers : 0U) |
               (K.ElideStraightlineBudgetCheck ? kPEFlagElideStraightlineBudgetCheck : 0U) |
               (K.InlineExternalTLB ? kPEFlagInlineExternalTLB : 0U) |
               (K.ReadOnlyMemory ? kPEFlagReadOnlyMemory : 0U) |
               (K.TrapFlagOrSingleStep ? kPEFlagTrapFlagOrSingleStep : 0U) |
               (S.WasPostRA ? kPEFlagWasPostRA : 0U) |
               (S.HasTrailingPartialInsn ? kPEFlagHasTrailingPartialInsn : 0U) |
               (N.Page1SpanSliced ? kPEFlagPage1SpanSliced : 0U) |
               (N.Page2SpanSliced ? kPEFlagPage2SpanSliced : 0U);
    EH.GuestArch = K.GuestArch;
    EH.AddressMode = K.AddressMode;
    EH.DispatchMode = K.DispatchMode;
    EH.RegionKind = static_cast<uint8_t>(K.RegionKind);
    EH.MaxInstructions = K.MaxInstructions;
    EH.EntryPC = K.EntryPC;
    EH.BasePC = K.BasePC;
    EH.RegionCodeSize = K.RegionCodeSize;
    EH.DecodedBytes = K.DecodedBytes;
    EH.Page2Base = K.Page2Base;
    EH.Page2Size = K.Page2Size;
    EH.Page1SpanOffset = N.Page1SpanOffset;
    EH.Page1SpanBytes = static_cast<uint32_t>(S.GuestBytesSize);
    EH.Page2SpanOffset = N.Page2SpanOffset;
    EH.Page2SpanBytes = static_cast<uint32_t>(S.Page2BytesSize);
    EH.BudgetMemoryPages = K.BudgetMemoryPages;
    EH.CodePageEpoch = K.CodePageEpoch;
    EH.PageAuthFlags = K.PageAuthFlags;
    EH.SessionId = K.SessionId;
    EH.DecodedInstructions = S.DecodedInstructions;
    EH.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
    EH.VerifiedMarkerCount = S.VerifiedMarkerCount;
    EH.ProducerMaxInstructions = S.ProducerMaxInstructions;
    EH.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    EH.CallSiteInsns = S.CallSiteInsns;
    EH.CallSiteBytes = S.CallSiteBytes;
    EH.CallSiteTarget = S.CallSiteTarget;
    EH.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
    EH.DataSize = static_cast<uint32_t>(S.DataSize);
    EH.ListSize = static_cast<uint32_t>(S.ListSize);
    if (K.SnapshotLimitDowngradedFrom != 0U) {
      EH.Flags |= kPEFlagDowngraded;
      EH.Reserved = K.SnapshotLimitDowngradedFrom;
    } else {
      EH.Reserved = 0U;
    }
    EH.BytesHash = N.BytesHash;
    EH.Page2BytesHash = N.Page2BytesHash;

    std::memcpy(OutPtr, &EH, sizeof(EH));
    OutPtr += sizeof(EH);
    std::memcpy(OutPtr, &ER.P1Id, sizeof(ER.P1Id));
    OutPtr += sizeof(ER.P1Id);
    std::memcpy(OutPtr, &ER.P2Id, sizeof(ER.P2Id));
    OutPtr += sizeof(ER.P2Id);
    std::memcpy(OutPtr, &ER.IRWireLen, sizeof(ER.IRWireLen));
    OutPtr += sizeof(ER.IRWireLen);
    OutPtr[0] = ER.IRIsLZ;
    OutPtr[1] = 0U;
    OutPtr[2] = 0U;
    OutPtr[3] = 0U;
    OutPtr += 4U;
    if (ER.IRIsLZ) {
      std::memcpy(OutPtr, S.CompactStorage.get() + S.DataOffset, ER.IRWireLen);
      OutPtr += ER.IRWireLen;
    } else {
      std::memcpy(OutPtr, S.DataPtr(), S.DataSize);
      OutPtr += S.DataSize;
      std::memcpy(OutPtr, S.ListPtr(), S.ListSize);
      OutPtr += S.ListSize;
    }
  }

  PortableBatchHeader BH {};
  BH.Magic = kPortableBatchMagic;
  BH.Version = kPortableBatchVersion;
  BH.EntryCount = static_cast<uint32_t>(Entries.size());
  BH.Flags = kPortableFlagBlobPool;
  BH.TotalBytes = static_cast<uint64_t>(TotalPayload);
  BH.Checksum64 = ColdFrontendReuseCache::HashGuestBytes64(
      OutBlob.data() + sizeof(PortableBatchHeader), TotalPayload);
  std::memcpy(OutBlob.data(), &BH, sizeof(BH));
  if (OutMaxSeq) {
    *OutMaxSeq = MaxSeq;
  }
  return true;
}

bool ColdProbeFallbackReuseSession::ExportBatchBlobPoolLZSince(
    uint64_t SinceSeq,
    std::vector<uint8_t>& OutBlob,
    uint64_t* OutMaxSeq) const {
  return ExportBatchBlobPoolLZChunk(SinceSeq, 0U, OutBlob, OutMaxSeq, nullptr);
}

bool ColdProbeFallbackReuseSession::ExportBatchBlobPoolLZChunk(
    uint64_t SinceSeq,
    size_t MaxEntries,
    std::vector<uint8_t>& OutBlob,
    uint64_t* OutNextSeq,
    bool* OutHasMore) const {
  OutBlob.clear();
  if (OutNextSeq) {
    *OutNextSeq = SinceSeq;
  }
  if (OutHasMore) {
    *OutHasMore = false;
  }
  if (ActiveCount_ > kMaxPortableBatchEntries) {
    return false;
  }
  struct WireBlobRef {
    const uint8_t* Ptr {nullptr};
    uint32_t Len {0};
    uint64_t Hash {0};
  };
  std::vector<WireBlobRef> WireBlobs;
  ExportPoolToWireScratch_.assign(GuestBlobPool_.size(), kInvalidSlotIdx);
  auto& PoolToWire = ExportPoolToWireScratch_;
  auto& RawBlobHT = ExportRawBlobHTScratch_;
  RawBlobHT.clear();
  constexpr uint64_t kRawBlobEmpty = static_cast<uint64_t>(kInvalidSlotIdx);
  size_t CandHint = 256U;
  auto RawBlobHTInsert = [&](uint32_t Id, uint64_t Hash) {
    if (RawBlobHT.empty() || (WireBlobs.size() * 2U > RawBlobHT.size())) {
      size_t NewSz = RawBlobHT.empty() ? 256U : (RawBlobHT.size() * 2U);
      const size_t TargetSz = std::max<size_t>(WireBlobs.size() * 2U, CandHint);
      while (NewSz < TargetSz) { NewSz *= 2U; }
      RawBlobHT.assign(NewSz, kRawBlobEmpty);
      const size_t Mask = NewSz - 1U;
      for (uint32_t B = 0U; B < static_cast<uint32_t>(WireBlobs.size()); ++B) {
        const uint64_t BH = WireBlobs[B].Hash;
        size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(BH)) & Mask;
        while (RawBlobHT[Pos] != kRawBlobEmpty) { Pos = (Pos + 1U) & Mask; }
        RawBlobHT[Pos] = (BH & 0xFFFFFFFF00000000ULL) | static_cast<uint64_t>(B);
      }
      return;
    }
    const size_t Mask = RawBlobHT.size() - 1U;
    size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Hash)) & Mask;
    while (RawBlobHT[Pos] != kRawBlobEmpty) { Pos = (Pos + 1U) & Mask; }
    RawBlobHT[Pos] = (Hash & 0xFFFFFFFF00000000ULL) | static_cast<uint64_t>(Id);
  };
  auto InternBlob = [&](uint32_t PoolIdx, const uint8_t* Ptr, size_t Len, uint64_t Hash) -> uint32_t {
    if (!Ptr || Len == 0U) {
      return kInvalidSlotIdx;
    }
    if (PoolIdx != kInvalidSlotIdx && PoolIdx < PoolToWire.size()) {
      if (PoolToWire[PoolIdx] != kInvalidSlotIdx) {
        return PoolToWire[PoolIdx];
      }
      const uint32_t Id = static_cast<uint32_t>(WireBlobs.size());
      PoolToWire[PoolIdx] = Id;
      WireBlobs.push_back({Ptr, static_cast<uint32_t>(Len), Hash});
      if (!RawBlobHT.empty()) { RawBlobHTInsert(Id, Hash); }
      return Id;
    }
    // O(1) tagged dedup for unpooled raw-producer slots (Z3 W476/W481/W490).
    if (RawBlobHT.empty()) {
      size_t NewSz = 256U;
      const size_t TargetSz = std::max<size_t>((WireBlobs.size() + 1U) * 2U, CandHint);
      while (NewSz < TargetSz) { NewSz *= 2U; }
      RawBlobHT.assign(NewSz, kRawBlobEmpty);
      const size_t Mask = NewSz - 1U;
      for (uint32_t B = 0U; B < static_cast<uint32_t>(WireBlobs.size()); ++B) {
        const uint64_t BH = WireBlobs[B].Hash;
        size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(BH)) & Mask;
        while (RawBlobHT[Pos] != kRawBlobEmpty) { Pos = (Pos + 1U) & Mask; }
        RawBlobHT[Pos] = (BH & 0xFFFFFFFF00000000ULL) | static_cast<uint64_t>(B);
      }
    }
    const uint64_t HashTag = Hash & 0xFFFFFFFF00000000ULL;
    const size_t Mask = RawBlobHT.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Hash)) & Mask;
         RawBlobHT[Pos] != kRawBlobEmpty;
         Pos = (Pos + 1U) & Mask) {
      const uint64_t Entry = RawBlobHT[Pos];
      if ((Entry & 0xFFFFFFFF00000000ULL) == HashTag) {
        const uint32_t B = static_cast<uint32_t>(Entry);
        if (WireBlobs[B].Hash == Hash && WireBlobs[B].Len == Len &&
            std::memcmp(WireBlobs[B].Ptr, Ptr, Len) == 0) {
          return B;
        }
      }
    }
    const uint32_t Id = static_cast<uint32_t>(WireBlobs.size());
    WireBlobs.push_back({Ptr, static_cast<uint32_t>(Len), Hash});
    RawBlobHTInsert(Id, Hash);
    return Id;
  };
  LastExportAudit_ = {};
  auto TEB0 = std::chrono::steady_clock::now();
  std::vector<std::pair<uint64_t, uint32_t>> Cand;
  Cand.reserve(ActiveCount_);
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    if (N.Active && N.InsertSeq > SinceSeq) {
      Cand.emplace_back(N.InsertSeq, Idx);
    }
  }
  bool HasMore = false;
  if (MaxEntries > 0U && Cand.size() > MaxEntries) {
    std::sort(Cand.begin(), Cand.end());
    Cand.resize(MaxEntries);
    HasMore = true;
  } else if (MaxEntries > 0U) {
    std::sort(Cand.begin(), Cand.end());
  }
  CandHint = std::min<size_t>(std::max<size_t>(256U, Cand.size() * 4U), 131072U);
  WireBlobs.reserve(std::min<size_t>(Cand.size() * 2U, kMaxPortableBatchEntries * 2U));
  struct PendingEntryRef {
    uint32_t SlotIdx {0};
    uint32_t P1Id {kInvalidSlotIdx};
    uint32_t P2Id {kInvalidSlotIdx};
    uint32_t IRWireLen {0};
    uint32_t DeferredOff {0};
    uint8_t IRIsLZ {0};
  };
  std::vector<PendingEntryRef> Entries;
  Entries.reserve(Cand.size());
  std::vector<uint8_t> DeferredLZ;
  size_t IRRawBytes = 0U;
  uint64_t MaxSeq = SinceSeq;
  for (const auto& Pair : Cand) {
    const uint32_t Idx = Pair.second;
    const auto& N = Slots_[Idx];
    const auto& S = N.Data.Snapshot;
    const bool SlotOk = (N.InMemLZBytes == 0U)
        ? (S.IsValid() && S.HasCompactStorage())
        : (S.CompactStorage && S.DataSize > 0U && S.ListSize > 0U);
    if (!SlotOk ||
        S.GuestBytesSize > std::numeric_limits<uint32_t>::max() ||
        S.Page2BytesSize > std::numeric_limits<uint32_t>::max() ||
        S.DataSize > std::numeric_limits<uint32_t>::max() ||
        S.ListSize > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    const uint32_t P1Id = InternBlob(N.P1PoolIdx, SlotP1Ptr(N), S.GuestBytesSize, N.BytesHash);
    const uint32_t P2Id = InternBlob(N.P2PoolIdx, SlotP2Ptr(N), S.Page2BytesSize, N.Page2BytesHash);
    uint8_t IsLZ = (N.InMemLZBytes > 0U) ? 1U : 0U;
    uint32_t IRWireLen = IsLZ ? N.InMemLZBytes : static_cast<uint32_t>(S.DataSize + S.ListSize);
    uint32_t DefOff = 0U;
    // Deferred export-time LZ77 compression for raw cold-miss producer slots (Z3 W476/W477):
    //   MaxRatio (default): 2-way+lazy CompressLZ77Raw (3.57x wire_ratio).
    //   FastLZ:             1-way greedy CompressLZ77WireFast (3x-4x faster export).
    //   HuffmanOnly:        skip LZ77 on raw IR slots (4-way Huffman only, fastest compressed).
    //   RawFast:            skip LZ77 & Huffman on raw IR slots (in-RAM worker-to-worker transfer).
    if (IsLZ == 0U && ExportWireMode_ != ExportWireMode::HuffmanOnly &&
        ExportWireMode_ != ExportWireMode::RawFast) {
      const size_t RawLen = S.DataSize + S.ListSize;
      size_t CompLen = 0U;
      bool Ok = false;
      if (ExportWireMode_ == ExportWireMode::MaxRatio) {
        Ok = CompressRawIRIntoScratch(S.DataPtr(), S.DataSize, S.ListPtr(), S.ListSize, CompLen);
      } else {
        const size_t WorstLen = sizeof(uint64_t) + RawLen + (RawLen / 128U) + 16U;
        if (RawLen > InMemLZRawScratchCap_) {
          InMemLZRawScratch_.reset(new uint8_t[RawLen]);
          InMemLZRawScratchCap_ = RawLen;
        }
        if (WorstLen > InMemLZCompScratchCap_) {
          InMemLZCompScratch_.reset(new uint8_t[WorstLen]);
          InMemLZCompScratchCap_ = WorstLen;
        }
        std::memcpy(InMemLZRawScratch_.get(), S.DataPtr(), S.DataSize);
        std::memcpy(InMemLZRawScratch_.get() + S.DataSize, S.ListPtr(), S.ListSize);
        CompLen = CompressLZ77WireFast(InMemLZRawScratch_.get(), RawLen, InMemLZCompScratch_.get());
        Ok = (CompLen > sizeof(uint64_t) && CompLen <= std::numeric_limits<uint32_t>::max());
      }
      if (Ok && CompLen < RawLen &&
          static_cast<uint64_t>(CompLen) * 100ULL <=
              static_cast<uint64_t>(RawLen) * static_cast<uint64_t>(MaxLZCompPct_) &&
          DeferredLZ.size() <= std::numeric_limits<uint32_t>::max() - CompLen) {
        DefOff = static_cast<uint32_t>(DeferredLZ.size());
        DeferredLZ.insert(DeferredLZ.end(), InMemLZCompScratch_.get(),
                          InMemLZCompScratch_.get() + CompLen);
        IRWireLen = static_cast<uint32_t>(CompLen);
        IsLZ = 1U;
      }
    }
    if (IRRawBytes > std::numeric_limits<uint32_t>::max() - IRWireLen) {
      return false;
    }
    IRRawBytes += IRWireLen;
    Entries.push_back({Idx, P1Id, P2Id, IRWireLen, DefOff, IsLZ});
    if (N.InsertSeq > MaxSeq) {
      MaxSeq = N.InsertSeq;
    }
  }

  // Section 1: raw BlobTable -> LZ77.
  size_t BlobRawBytes = 0U;
  for (const auto& WB : WireBlobs) {
    if (BlobRawBytes > std::numeric_limits<uint32_t>::max() - (12U + WB.Len)) {
      return false;
    }
    BlobRawBytes += 12U + WB.Len;
  }
  auto EnsureExpBuf = [](std::unique_ptr<uint8_t[]>& Buf, size_t& Cap, size_t Need) -> uint8_t* {
    if (Need == 0U) { return nullptr; }
    if (Need > Cap) {
      Buf.reset(new uint8_t[Need]);
      Cap = Need;
    }
    return Buf.get();
  };
  uint8_t* BlobRawPtr = EnsureExpBuf(ExportBlobRawScratch_, ExportBlobRawCap_, BlobRawBytes);
  {
    uint8_t* P = BlobRawPtr;
    for (const auto& WB : WireBlobs) {
      std::memcpy(P, &WB.Len, 4U); P += 4U;
      std::memcpy(P, &WB.Hash, 8U); P += 8U;
      std::memcpy(P, WB.Ptr, WB.Len); P += WB.Len;
    }
  }
  const size_t BlobCompCap = sizeof(uint64_t) + BlobRawBytes + (BlobRawBytes / 128U) + 16U;
  uint8_t* BlobCompPtr = EnsureExpBuf(ExportBlobCompScratch_, ExportBlobCompCap_, BlobCompCap);
  auto TEBC0 = std::chrono::steady_clock::now();
  LastExportAudit_.BlobDedupMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(TEBC0 - TEB0).count() / 1e6;
  const size_t BlobCompBytes = (ExportWireMode_ == ExportWireMode::MaxRatio)
      ? CompressLZ77Raw(BlobRawPtr, BlobRawBytes, BlobCompPtr)
      : (ExportWireMode_ == ExportWireMode::RawFast)
            ? CompressLZ77LiteralOnly(BlobRawPtr, BlobRawBytes, BlobCompPtr)
            : CompressLZ77WireFast(BlobRawPtr, BlobRawBytes, BlobCompPtr);
  auto TEH0 = std::chrono::steady_clock::now();
  LastExportAudit_.BlobCompMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(TEH0 - TEBC0).count() / 1e6;
  LastExportAudit_.BlobRawBytes = BlobRawBytes;
  LastExportAudit_.BlobCompBytes = BlobCompBytes;

  // Section 2: raw EntryHeaders (192B/entry) -> LZ77.
  constexpr size_t kHdrRecBytes = sizeof(PortableEntryHeader) + 16U;
  const size_t HdrRawBytes = Entries.size() * kHdrRecBytes;
  uint8_t* HdrRawPtr = EnsureExpBuf(ExportHdrRawScratch_, ExportHdrRawCap_, HdrRawBytes);
  {
    uint8_t* OutPtr = HdrRawPtr;
    for (const auto& ER : Entries) {
      const auto& N = Slots_[ER.SlotIdx];
      const auto& K = N.Data.Key;
      const auto& S = N.Data.Snapshot;
      PortableEntryHeader EH {};
      EH.EntryMagic = kPortableEntryMagic;
      EH.Flags = (K.HasPage2 ? kPEFlagHasPage2 : 0U) |
                 (K.BudgetContextSafe ? kPEFlagBudgetContextSafe : 0U) |
                 (K.Compat32 ? kPEFlagCompat32 : 0U) |
                 (K.EnableMultiblock ? kPEFlagEnableMultiblock : 0U) |
                 (K.MultiblockClosed ? kPEFlagMultiblockClosed : 0U) |
                 (K.EnableTailChaining ? kPEFlagEnableTailChaining : 0U) |
                 (K.HoistFastMemHelpers ? kPEFlagHoistFastMemHelpers : 0U) |
                 (K.ElideStraightlineBudgetCheck ? kPEFlagElideStraightlineBudgetCheck : 0U) |
                 (K.InlineExternalTLB ? kPEFlagInlineExternalTLB : 0U) |
                 (K.ReadOnlyMemory ? kPEFlagReadOnlyMemory : 0U) |
                 (K.TrapFlagOrSingleStep ? kPEFlagTrapFlagOrSingleStep : 0U) |
                 (S.WasPostRA ? kPEFlagWasPostRA : 0U) |
                 (S.HasTrailingPartialInsn ? kPEFlagHasTrailingPartialInsn : 0U) |
                 (N.Page1SpanSliced ? kPEFlagPage1SpanSliced : 0U) |
                 (N.Page2SpanSliced ? kPEFlagPage2SpanSliced : 0U);
      EH.GuestArch = K.GuestArch;
      EH.AddressMode = K.AddressMode;
      EH.DispatchMode = K.DispatchMode;
      EH.RegionKind = static_cast<uint8_t>(K.RegionKind);
      EH.MaxInstructions = K.MaxInstructions;
      EH.EntryPC = K.EntryPC;
      EH.BasePC = K.BasePC;
      EH.RegionCodeSize = K.RegionCodeSize;
      EH.DecodedBytes = K.DecodedBytes;
      EH.Page2Base = K.Page2Base;
      EH.Page2Size = K.Page2Size;
      EH.Page1SpanOffset = N.Page1SpanOffset;
      EH.Page1SpanBytes = static_cast<uint32_t>(S.GuestBytesSize);
      EH.Page2SpanOffset = N.Page2SpanOffset;
      EH.Page2SpanBytes = static_cast<uint32_t>(S.Page2BytesSize);
      EH.BudgetMemoryPages = K.BudgetMemoryPages;
      EH.CodePageEpoch = K.CodePageEpoch;
      EH.PageAuthFlags = K.PageAuthFlags;
      EH.SessionId = K.SessionId;
      EH.DecodedInstructions = S.DecodedInstructions;
      EH.VerifiedSnapshotReads = S.VerifiedSnapshotReads;
      EH.VerifiedMarkerCount = S.VerifiedMarkerCount;
      EH.ProducerMaxInstructions = S.ProducerMaxInstructions;
      EH.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
      EH.CallSiteInsns = S.CallSiteInsns;
      EH.CallSiteBytes = S.CallSiteBytes;
      EH.CallSiteTarget = S.CallSiteTarget;
      EH.SnapshotMarkerFlags = S.SnapshotMarkerFlags;
      EH.DataSize = static_cast<uint32_t>(S.DataSize);
      EH.ListSize = static_cast<uint32_t>(S.ListSize);
      if (K.SnapshotLimitDowngradedFrom != 0U) {
        EH.Flags |= kPEFlagDowngraded;
        EH.Reserved = K.SnapshotLimitDowngradedFrom;
      } else {
        EH.Reserved = 0U;
      }
      EH.BytesHash = N.BytesHash;
      EH.Page2BytesHash = N.Page2BytesHash;

      std::memcpy(OutPtr, &EH, sizeof(EH)); OutPtr += sizeof(EH);
      std::memcpy(OutPtr, &ER.P1Id, 4U); OutPtr += 4U;
      std::memcpy(OutPtr, &ER.P2Id, 4U); OutPtr += 4U;
      std::memcpy(OutPtr, &ER.IRWireLen, 4U); OutPtr += 4U;
      OutPtr[0] = ER.IRIsLZ; OutPtr[1] = 0U; OutPtr[2] = 0U; OutPtr[3] = 0U; OutPtr += 4U;
    }
  }
  const size_t HdrCompCap = sizeof(uint64_t) + HdrRawBytes + (HdrRawBytes / 128U) + 16U;
  uint8_t* HdrCompPtr = EnsureExpBuf(ExportHdrCompScratch_, ExportHdrCompCap_, HdrCompCap);
  const size_t HdrCompBytes = (ExportWireMode_ == ExportWireMode::MaxRatio)
      ? CompressLZ77Raw(HdrRawPtr, HdrRawBytes, HdrCompPtr)
      : (ExportWireMode_ == ExportWireMode::RawFast)
            ? CompressLZ77LiteralOnly(HdrRawPtr, HdrRawBytes, HdrCompPtr)
            : CompressLZ77WireFast(HdrRawPtr, HdrRawBytes, HdrCompPtr);
  LastExportAudit_.HdrSerMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEH0).count() / 1e6;

  // Section 3: RawFast skips intermediate gather, histogram, and Huffman completely (IRMode=0, Z3 W480)!
  constexpr size_t kSecHdrBytes = 32U; // 7x uint32_t + IRMode + pad[3].
  if (ExportWireMode_ == ExportWireMode::RawFast) {
    auto TEG0 = std::chrono::steady_clock::now();
    const size_t PayloadBytes = kSecHdrBytes + BlobCompBytes + HdrCompBytes + IRRawBytes;
    OutBlob.resize(sizeof(PortableBatchHeader) + PayloadBytes);
    uint8_t* BasePtr = OutBlob.data() + sizeof(PortableBatchHeader);
    const uint32_t BCount32 = static_cast<uint32_t>(WireBlobs.size());
    const uint32_t BRaw32 = static_cast<uint32_t>(BlobRawBytes);
    const uint32_t BComp32 = static_cast<uint32_t>(BlobCompBytes);
    const uint32_t HRaw32 = static_cast<uint32_t>(HdrRawBytes);
    const uint32_t HComp32 = static_cast<uint32_t>(HdrCompBytes);
    const uint32_t IRRaw32 = static_cast<uint32_t>(IRRawBytes);
    const uint32_t IRComp32 = IRRaw32;
    std::memcpy(BasePtr + 0U, &BCount32, 4U);
    std::memcpy(BasePtr + 4U, &BRaw32, 4U);
    std::memcpy(BasePtr + 8U, &BComp32, 4U);
    std::memcpy(BasePtr + 12U, &HRaw32, 4U);
    std::memcpy(BasePtr + 16U, &HComp32, 4U);
    std::memcpy(BasePtr + 20U, &IRRaw32, 4U);
    std::memcpy(BasePtr + 24U, &IRComp32, 4U);
    BasePtr[28] = 0U; BasePtr[29] = 0U; BasePtr[30] = 0U; BasePtr[31] = 0U;
    // Fused single-pass copy + streaming kPortableFlagParallelHash4 (eliminates
    // the second 10.9 MiB DRAM read pass — 100% bit-identical Checksum64, Z3 W494).
    ParallelHash4Streamer HS(PayloadBytes);
    HS.UpdateOnly(BasePtr, kSecHdrBytes);
    uint8_t* OutPtr = BasePtr + kSecHdrBytes;
    HS.CopyAndUpdate(OutPtr, BlobCompPtr, BlobCompBytes); OutPtr += BlobCompBytes;
    HS.CopyAndUpdate(OutPtr, HdrCompPtr, HdrCompBytes); OutPtr += HdrCompBytes;
    for (const auto& ER : Entries) {
      const auto& S = Slots_[ER.SlotIdx].Data.Snapshot;
      if (ER.IRIsLZ) {
        HS.CopyAndUpdate(OutPtr, S.CompactStorage.get() + S.DataOffset, ER.IRWireLen);
        OutPtr += ER.IRWireLen;
      } else {
        const uint8_t* DPtr = S.DataPtr();
        const uint8_t* LPtr = S.ListPtr();
        if (LPtr == DPtr + S.DataSize) {
          const size_t Tot = S.DataSize + S.ListSize;
          HS.CopyAndUpdate(OutPtr, DPtr, Tot);
          OutPtr += Tot;
        } else {
          HS.CopyAndUpdate(OutPtr, DPtr, S.DataSize); OutPtr += S.DataSize;
          HS.CopyAndUpdate(OutPtr, LPtr, S.ListSize); OutPtr += S.ListSize;
        }
      }
    }
    LastExportAudit_.IRGatherMs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEG0).count() / 1e6;
    auto TEChk0 = std::chrono::steady_clock::now();
    PortableBatchHeader BH {};
    BH.Magic = kPortableBatchMagic;
    BH.Version = kPortableBatchVersion;
    BH.EntryCount = static_cast<uint32_t>(Entries.size());
    BH.Flags = kPortableFlagBlobPoolLZ | kPortableFlagParallelHash4;
    BH.TotalBytes = static_cast<uint64_t>(PayloadBytes);
    BH.Checksum64 = HS.Finalize();
    LastExportAudit_.ChecksumMs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEChk0).count() / 1e6;
    std::memcpy(OutBlob.data(), &BH, sizeof(BH));
    if (OutNextSeq) { *OutNextSeq = MaxSeq; }
    if (OutHasMore) { *OutHasMore = HasMore; }
    return true;
  }

  // Section 3: fused copy + L1-hot 8-way uint64_t source histogram (avoids
  // intra-iteration store-to-load stalls on zero-heavy FEX IR words — Z3 W482) +
  // branchless 4-way MSB-aligned canonical Huffman (<=12-bit, contiguous quarters — Z3 W471).
  auto TEG0 = std::chrono::steady_clock::now();
  uint8_t* IRRawPtr = EnsureExpBuf(ExportIRRawScratch_, ExportIRRawCap_, IRRawBytes);
  uint32_t Freq[256] {};
  {
    alignas(64) uint32_t F0[256] {}, F1[256] {}, F2[256] {}, F3[256] {};
    alignas(64) uint32_t F4[256] {}, F5[256] {}, F6[256] {}, F7[256] {};
    uint64_t ZeroBytes = 0ULL;
    // Single-pass 16B unrolled fused copy + 8-way histogram (reads IR once — Z3 W493).
    auto CopyAndHist64 = [&](uint8_t* Dst, const uint8_t* Src, size_t Len) noexcept {
      size_t I = 0U;
      for (; I + 16U <= Len; I += 16U) {
        uint64_t V0 = 0ULL, V1 = 0ULL;
        std::memcpy(&V0, Src + I, 8U);
        std::memcpy(&V1, Src + I + 8U, 8U);
        std::memcpy(Dst + I, &V0, 8U);
        std::memcpy(Dst + I + 8U, &V1, 8U);
        if (V0 == 0ULL) {
          ZeroBytes += 8ULL;
        } else {
          ++F0[V0 & 0xFFU]; ++F1[(V0 >> 8) & 0xFFU];
          ++F2[(V0 >> 16) & 0xFFU]; ++F3[(V0 >> 24) & 0xFFU];
          ++F4[(V0 >> 32) & 0xFFU]; ++F5[(V0 >> 40) & 0xFFU];
          ++F6[(V0 >> 48) & 0xFFU]; ++F7[(V0 >> 56) & 0xFFU];
        }
        if (V1 == 0ULL) {
          ZeroBytes += 8ULL;
        } else {
          ++F0[V1 & 0xFFU]; ++F1[(V1 >> 8) & 0xFFU];
          ++F2[(V1 >> 16) & 0xFFU]; ++F3[(V1 >> 24) & 0xFFU];
          ++F4[(V1 >> 32) & 0xFFU]; ++F5[(V1 >> 40) & 0xFFU];
          ++F6[(V1 >> 48) & 0xFFU]; ++F7[(V1 >> 56) & 0xFFU];
        }
      }
      for (; I + 8U <= Len; I += 8U) {
        uint64_t V = 0ULL;
        std::memcpy(&V, Src + I, 8U);
        std::memcpy(Dst + I, &V, 8U);
        if (V == 0ULL) {
          ZeroBytes += 8ULL;
        } else {
          ++F0[V & 0xFFU]; ++F1[(V >> 8) & 0xFFU];
          ++F2[(V >> 16) & 0xFFU]; ++F3[(V >> 24) & 0xFFU];
          ++F4[(V >> 32) & 0xFFU]; ++F5[(V >> 40) & 0xFFU];
          ++F6[(V >> 48) & 0xFFU]; ++F7[(V >> 56) & 0xFFU];
        }
      }
      for (; I < Len; ++I) {
        const uint8_t B = Src[I];
        Dst[I] = B;
        ++F0[B];
      }
    };
    uint8_t* W = IRRawPtr;
    for (const auto& ER : Entries) {
      const auto& S = Slots_[ER.SlotIdx].Data.Snapshot;
      if (ER.IRIsLZ) {
        const uint8_t* Src = (Slots_[ER.SlotIdx].InMemLZBytes > 0U)
            ? (S.CompactStorage.get() + S.DataOffset)
            : (DeferredLZ.data() + ER.DeferredOff);
        CopyAndHist64(W, Src, ER.IRWireLen);
        W += ER.IRWireLen;
      } else {
        const uint8_t* DPtr = S.DataPtr();
        const uint8_t* LPtr = S.ListPtr();
        if (LPtr == DPtr + S.DataSize) {
          const size_t Tot = S.DataSize + S.ListSize;
          CopyAndHist64(W, DPtr, Tot);
          W += Tot;
        } else {
          CopyAndHist64(W, DPtr, S.DataSize); W += S.DataSize;
          CopyAndHist64(W, LPtr, S.ListSize); W += S.ListSize;
        }
      }
    }
    for (uint32_t S = 0U; S < 256U; ++S) {
      Freq[S] = F0[S] + F1[S] + F2[S] + F3[S] + F4[S] + F5[S] + F6[S] + F7[S];
    }
    Freq[0] += static_cast<uint32_t>(ZeroBytes);
  }
  LastExportAudit_.IRGatherMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEG0).count() / 1e6;
  auto TEHE0 = std::chrono::steady_clock::now();
  uint8_t Lens[256] {};
  ComputeHuffLengths(Freq, Lens);
  uint16_t NumSyms = 0U;
  uint64_t TotalBits = 0ULL;
  for (uint32_t S = 0U; S < 256U; ++S) {
    if (Lens[S] > 0U) {
      ++NumSyms;
      TotalBits += static_cast<uint64_t>(Freq[S]) * static_cast<uint64_t>(Lens[S]);
    }
  }
  // Upper-bound size for 4-way Huffman (4-byte length table + up to 1 pad byte/lane).
  const size_t HuffTableHdr = 2U + static_cast<size_t>(NumSyms) * 2U + 16U;
  const size_t HuffMaxEst = (IRRawBytes < 64U)
      ? IRRawBytes
      : (HuffTableHdr + static_cast<size_t>((TotalBits + 31ULL) >> 3));
  const bool TryHuff = (IRRawBytes >= 64U) && (HuffMaxEst < IRRawBytes);

  const size_t ReserveIR = TryHuff ? (HuffMaxEst + 64U) : IRRawBytes;
  OutBlob.resize(sizeof(PortableBatchHeader) + kSecHdrBytes + BlobCompBytes + HdrCompBytes + ReserveIR);
  uint8_t* BasePtr = OutBlob.data() + sizeof(PortableBatchHeader);
  uint8_t* OutPtr = BasePtr + kSecHdrBytes;
  std::memcpy(OutPtr, BlobCompPtr, BlobCompBytes); OutPtr += BlobCompBytes;
  std::memcpy(OutPtr, HdrCompPtr, HdrCompBytes); OutPtr += HdrCompBytes;

  uint8_t IRMode = 0U;
  size_t IRCompBytes = IRRawBytes;
  if (TryHuff) {
    HuffCode Codes[256];
    BuildCanonicalHuffCodes(Lens, Codes);
    uint8_t* HStart = OutPtr;
    std::memcpy(OutPtr, &NumSyms, 2U); OutPtr += 2U;
    for (uint32_t S = 0U; S < 256U; ++S) {
      if (Lens[S] > 0U) {
        *OutPtr++ = static_cast<uint8_t>(S);
        *OutPtr++ = Lens[S];
      }
    }
    uint8_t* LaneLenPtr = OutPtr;
    OutPtr += 16U;
    const size_t Q = IRRawBytes / 4U;
    const uint8_t* InLane[4] = {
      IRRawPtr, IRRawPtr + Q, IRRawPtr + 2U * Q, IRRawPtr + 3U * Q
    };
    const size_t LaneRaw[4] = {Q, Q, Q, IRRawBytes - 3U * Q};
    uint32_t LaneCompLen[4] {};
    // Encode each quarter using branchless MSB-aligned 4-symbol WriteBE64 flush;
    // for >=256 KiB payloads on LE hosts, use lazy 2-symbol Enc2[65536] lookup (Z3 W481).
    uint32_t* Enc2Ptr = nullptr;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (IRRawBytes >= 262144U) {
      if (!ExportHuffEnc2Scratch_) {
        ExportHuffEnc2Scratch_.reset(new uint32_t[65536U]);
      }
      Enc2Ptr = ExportHuffEnc2Scratch_.get();
      uint8_t ActiveSyms[256];
      uint32_t ActiveCnt = 0U;
      for (uint32_t S = 0U; S < 256U; ++S) {
        if (Lens[S] > 0U) { ActiveSyms[ActiveCnt++] = static_cast<uint8_t>(S); }
      }
      for (uint32_t IA = 0U; IA < ActiveCnt; ++IA) {
        const uint32_t A = ActiveSyms[IA];
        const uint32_t CA = Codes[A].Code;
        const uint32_t LA = Codes[A].Len;
        for (uint32_t IB = 0U; IB < ActiveCnt; ++IB) {
          const uint32_t B = ActiveSyms[IB];
          const uint32_t LB = Codes[B].Len;
          Enc2Ptr[A | (B << 8)] = (((CA << LB) | Codes[B].Code) << 8) | (LA + LB);
        }
      }
    }
#endif
    for (int L = 0; L < 4; ++L) {
      uint8_t* LStart = OutPtr;
      const uint8_t* P = InLane[L];
      const size_t N = LaneRaw[L];
      uint64_t BitBuf = 0ULL;
      uint32_t BitCnt = 0U;
      size_t K = 0U;
      if (Enc2Ptr) {
        // 8-symbol unroll issuing 4 Enc2[65536] lookups upfront with branchless
        // WriteBE64 flush (W492 proved conditional flush branch regresses +30.1% — Z3 W493).
        for (; K + 8U <= N; K += 8U) {
          uint64_t W8 = 0ULL;
          std::memcpy(&W8, P + K, 8U);
          const uint32_t E01 = Enc2Ptr[W8 & 0xFFFFU];
          const uint32_t E23 = Enc2Ptr[(W8 >> 16) & 0xFFFFU];
          const uint32_t E45 = Enc2Ptr[(W8 >> 32) & 0xFFFFU];
          const uint32_t E67 = Enc2Ptr[W8 >> 48];
          const uint32_t L23 = E23 & 0xFFU;
          const uint32_t LenA = (E01 & 0xFFU) + L23;
          const uint64_t WordA = (static_cast<uint64_t>(E01 >> 8) << L23) |
                                 static_cast<uint64_t>(E23 >> 8);
          WriteBE64(OutPtr, BitBuf);
          const uint32_t BO1 = BitCnt >> 3;
          OutPtr += BO1;
          BitCnt &= 7U;
          BitBuf <<= (BO1 << 3);
          BitCnt += LenA;
          BitBuf |= WordA << (64U - BitCnt);
          const uint32_t L67 = E67 & 0xFFU;
          const uint32_t LenB = (E45 & 0xFFU) + L67;
          const uint64_t WordB = (static_cast<uint64_t>(E45 >> 8) << L67) |
                                 static_cast<uint64_t>(E67 >> 8);
          WriteBE64(OutPtr, BitBuf);
          const uint32_t BO2 = BitCnt >> 3;
          OutPtr += BO2;
          BitCnt &= 7U;
          BitBuf <<= (BO2 << 3);
          BitCnt += LenB;
          BitBuf |= WordB << (64U - BitCnt);
        }
        for (; K + 4U <= N; K += 4U) {
          uint16_t P01 = 0U, P23 = 0U;
          std::memcpy(&P01, P + K, 2U);
          std::memcpy(&P23, P + K + 2U, 2U);
          const uint32_t E01 = Enc2Ptr[P01];
          const uint32_t E23 = Enc2Ptr[P23];
          const uint32_t L23 = E23 & 0xFFU;
          const uint32_t Len4 = (E01 & 0xFFU) + L23;
          const uint64_t Word4 = (static_cast<uint64_t>(E01 >> 8) << L23) |
                                 static_cast<uint64_t>(E23 >> 8);
          WriteBE64(OutPtr, BitBuf);
          const uint32_t BytesOut = BitCnt >> 3;
          OutPtr += BytesOut;
          BitCnt &= 7U;
          BitBuf <<= (BytesOut << 3);
          BitCnt += Len4;
          BitBuf |= Word4 << (64U - BitCnt);
        }
      } else {
        for (; K + 4U <= N; K += 4U) {
          const HuffCode C0 = Codes[P[K]];
          const HuffCode C1 = Codes[P[K + 1U]];
          const HuffCode C2 = Codes[P[K + 2U]];
          const HuffCode C3 = Codes[P[K + 3U]];
          const uint32_t L23 = C2.Len + C3.Len;
          const uint32_t L123 = C1.Len + L23;
          const uint32_t Len4 = C0.Len + L123;
          const uint64_t Word4 = (static_cast<uint64_t>(C0.Code) << L123) |
                                 (static_cast<uint64_t>(C1.Code) << L23) |
                                 (static_cast<uint64_t>(C2.Code) << C3.Len) |
                                 static_cast<uint64_t>(C3.Code);
          WriteBE64(OutPtr, BitBuf);
          const uint32_t BytesOut = BitCnt >> 3;
          OutPtr += BytesOut;
          BitCnt &= 7U;
          BitBuf <<= (BytesOut << 3);
          BitCnt += Len4;
          BitBuf |= Word4 << (64U - BitCnt);
        }
      }
      // Convert MSB-aligned remaining bits back to LSB-aligned for tail loop.
      BitBuf = (BitCnt > 0U) ? (BitBuf >> (64U - BitCnt)) : 0ULL;
      for (; K < N; ++K) {
        const HuffCode C0 = Codes[P[K]];
        if (BitCnt + C0.Len >= 64U) {
          const uint32_t Room = 64U - BitCnt;
          const uint32_t Rem = C0.Len - Room;
          WriteBE64(OutPtr, (BitBuf << Room) | (static_cast<uint64_t>(C0.Code) >> Rem));
          OutPtr += 8U;
          BitCnt = Rem;
          BitBuf = (Rem > 0U) ? (static_cast<uint64_t>(C0.Code) & ((1ULL << Rem) - 1ULL)) : 0ULL;
        } else {
          BitBuf = (BitBuf << C0.Len) | static_cast<uint64_t>(C0.Code);
          BitCnt += C0.Len;
        }
      }
      while (BitCnt >= 8U) {
        BitCnt -= 8U;
        *OutPtr++ = static_cast<uint8_t>((BitBuf >> BitCnt) & 0xFFU);
      }
      if (BitCnt > 0U) {
        *OutPtr++ = static_cast<uint8_t>((BitBuf << (8U - BitCnt)) & 0xFFU);
      }
      LaneCompLen[L] = static_cast<uint32_t>(OutPtr - LStart);
    }
    const size_t ActualHuff = static_cast<size_t>(OutPtr - HStart);
    if (ActualHuff < IRRawBytes) {
      for (int L = 0; L < 4; ++L) {
        std::memcpy(LaneLenPtr + L * 4, &LaneCompLen[L], 4U);
      }
      IRMode = 1U;
      IRCompBytes = ActualHuff;
    } else {
      OutPtr = HStart;
    }
  }
  if (IRMode == 0U && IRRawBytes > 0U) {
    std::memcpy(OutPtr, IRRawPtr, IRRawBytes);
    OutPtr += IRRawBytes;
  }

  const size_t TotalPayload = kSecHdrBytes + BlobCompBytes + HdrCompBytes + IRCompBytes;
  OutBlob.resize(sizeof(PortableBatchHeader) + TotalPayload);
  BasePtr = OutBlob.data() + sizeof(PortableBatchHeader);

  const uint32_t U32BlobCount = static_cast<uint32_t>(WireBlobs.size());
  const uint32_t U32BlobRaw = static_cast<uint32_t>(BlobRawBytes);
  const uint32_t U32BlobComp = static_cast<uint32_t>(BlobCompBytes);
  const uint32_t U32HdrRaw = static_cast<uint32_t>(HdrRawBytes);
  const uint32_t U32HdrComp = static_cast<uint32_t>(HdrCompBytes);
  const uint32_t U32IRRaw = static_cast<uint32_t>(IRRawBytes);
  const uint32_t U32IRComp = static_cast<uint32_t>(IRCompBytes);
  std::memcpy(BasePtr + 0U, &U32BlobCount, 4U);
  std::memcpy(BasePtr + 4U, &U32BlobRaw, 4U);
  std::memcpy(BasePtr + 8U, &U32BlobComp, 4U);
  std::memcpy(BasePtr + 12U, &U32HdrRaw, 4U);
  std::memcpy(BasePtr + 16U, &U32HdrComp, 4U);
  std::memcpy(BasePtr + 20U, &U32IRRaw, 4U);
  std::memcpy(BasePtr + 24U, &U32IRComp, 4U);
  BasePtr[28U] = IRMode; BasePtr[29U] = 0U; BasePtr[30U] = 0U; BasePtr[31U] = 0U;

  const bool UseParallelHash4 = EnableParallelChecksum_ ||
      (ExportWireMode_ == ExportWireMode::HuffmanOnly);
  PortableBatchHeader BH {};
  BH.Magic = kPortableBatchMagic;
  BH.Version = kPortableBatchVersion;
  BH.EntryCount = static_cast<uint32_t>(Entries.size());
  BH.Flags = kPortableFlagBlobPoolLZ | (UseParallelHash4 ? kPortableFlagParallelHash4 : 0U);
  BH.TotalBytes = static_cast<uint64_t>(TotalPayload);
  LastExportAudit_.HuffEncodeMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEHE0).count() / 1e6;
  auto TEChk0 = std::chrono::steady_clock::now();
  BH.Checksum64 = UseParallelHash4
      ? HashParallel4Bytes64(OutBlob.data() + sizeof(PortableBatchHeader), TotalPayload)
      : ColdFrontendReuseCache::HashGuestBytes64(
            OutBlob.data() + sizeof(PortableBatchHeader), TotalPayload);
  LastExportAudit_.ChecksumMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TEChk0).count() / 1e6;
  std::memcpy(OutBlob.data(), &BH, sizeof(BH));
  if (OutNextSeq) {
    *OutNextSeq = MaxSeq;
  }
  if (OutHasMore) {
    *OutHasMore = HasMore;
  }
  return true;
}

void ColdProbeFallbackReuseSession::GetGuestBlobPoolStats(
    size_t& OutLiveBlobs, size_t& OutLiveBytes, size_t& OutSlotCount) const noexcept {
  OutLiveBlobs = 0U;
  OutLiveBytes = 0U;
  OutSlotCount = GuestBlobPool_.size();
  for (const auto& E : GuestBlobPool_) {
    if (E.RefCount > 0U) {
      ++OutLiveBlobs;
      OutLiveBytes += E.Len;
    }
  }
}

bool ColdProbeFallbackReuseSession::VerifyInternalInvariants() const noexcept {
  // 1. Active LRU walk forward & backward must match ActiveCount_.
  size_t FwdCnt = 0U, BwdCnt = 0U;
  for (uint32_t I = Head_; I != kInvalidSlotIdx; I = Slots_[I].Next) {
    if (I >= Slots_.size() || !Slots_[I].Active || ++FwdCnt > Slots_.size()) { return false; }
  }
  for (uint32_t I = Tail_; I != kInvalidSlotIdx; I = Slots_[I].Prev) {
    if (I >= Slots_.size() || !Slots_[I].Active || ++BwdCnt > Slots_.size()) { return false; }
  }
  if (FwdCnt != ActiveCount_ || BwdCnt != ActiveCount_) { return false; }

  // 2. GuestBlobPool_ and ImportSlabs_ refcounts/accounting must match active slots exactly.
  std::vector<uint32_t> RefCheck(GuestBlobPool_.size(), 0U);
  std::vector<uint32_t> SlabRefCheck(ImportSlabs_.size(), 0U);
  for (uint32_t I = 0U; I < static_cast<uint32_t>(Slots_.size()); ++I) {
    const auto& N = Slots_[I];
    if (!N.Active) {
      if (N.P1PoolIdx != kInvalidSlotIdx || N.P2PoolIdx != kInvalidSlotIdx ||
          N.SlabIdx != kInvalidSlotIdx || N.Data.Snapshot.SlabBase != nullptr ||
          N.HotIdx != kInvalidSlotIdx) {
        return false;
      }
      continue;
    }
    if (N.SlabIdx != kInvalidSlotIdx) {
      if (N.SlabIdx >= ImportSlabs_.size() || N.Data.Snapshot.SlabBase == nullptr) {
        return false;
      }
      ++SlabRefCheck[N.SlabIdx];
    } else if (N.Data.Snapshot.SlabBase != nullptr) {
      return false;
    }
    if (N.P1PoolIdx != kInvalidSlotIdx) {
      if (N.P1PoolIdx >= GuestBlobPool_.size()) { return false; }
      ++RefCheck[N.P1PoolIdx];
    }
    if (N.P2PoolIdx != kInvalidSlotIdx) {
      if (N.P2PoolIdx >= GuestBlobPool_.size()) { return false; }
      ++RefCheck[N.P2PoolIdx];
    }
    if (N.HotIdx != kInvalidSlotIdx) {
      if (N.HotIdx >= HotSlots_.size() || HotSlots_[N.HotIdx].OwnerSlotIdx != I) {
        return false;
      }
    }
  }
  size_t SumBytes = 0U;
  for (size_t B = 0U; B < GuestBlobPool_.size(); ++B) {
    const auto& E = GuestBlobPool_[B];
    if (E.RefCount != RefCheck[B]) { return false; }
    if (E.RefCount > 0U) {
      if (!E.Bytes || E.Len == 0U) { return false; }
      SumBytes += E.Len;
    } else if (E.Bytes || E.Len != 0U) {
      return false;
    }
  }
  if (SumBytes != GuestBlobPoolBytes_) { return false; }
  size_t SumSlabBytes = 0U;
  for (size_t SIdx = 0U; SIdx < ImportSlabs_.size(); ++SIdx) {
    const auto& SL = ImportSlabs_[SIdx];
    if (SL.RefCount != SlabRefCheck[SIdx]) { return false; }
    if (SL.RefCount > 0U) {
      if (!SL.Buf || SL.Bytes == 0U) { return false; }
      SumSlabBytes += SL.Bytes;
    } else if (SL.Buf || SL.Bytes != 0U) {
      return false;
    }
  }
  if (SumSlabBytes != ImportSlabBytes_) { return false; }

  // 3. HotTier LRU walk & back-links must match HotActiveCount_ and HotBytes_.
  size_t HFwd = 0U, HBwd = 0U, HBytes = 0U;
  for (uint32_t H = HotHead_; H != kInvalidSlotIdx; H = HotSlots_[H].Next) {
    if (H >= HotSlots_.size() || ++HFwd > HotSlots_.size()) { return false; }
    const auto& HS = HotSlots_[H];
    if (HS.OwnerSlotIdx >= Slots_.size() || !Slots_[HS.OwnerSlotIdx].Active ||
        Slots_[HS.OwnerSlotIdx].HotIdx != H) {
      return false;
    }
    HBytes += HS.DataSize + HS.ListSize;
  }
  for (uint32_t H = HotTail_; H != kInvalidSlotIdx; H = HotSlots_[H].Prev) {
    if (H >= HotSlots_.size() || ++HBwd > HotSlots_.size()) { return false; }
  }
  if (HFwd != HotActiveCount_ || HBwd != HotActiveCount_ || HBytes != HotBytes_) { return false; }
  return true;
}

bool ColdProbeFallbackReuseSession::ImportBatchBlobPoolLZ(
    uint32_t EntryCount,
    const uint8_t* PayloadData,
    size_t PayloadSize,
    size_t* OutImportedCount,
    uint64_t OverrideSessionId,
    const uint64_t* DeferredP4Checksum) {
  constexpr size_t kSecHdrBytes = 32U;
  constexpr size_t kHdrRecBytes = sizeof(PortableEntryHeader) + 16U;
  if (PayloadSize < kSecHdrBytes) {
    return false;
  }
  uint32_t BlobCount = 0U, BlobRawBytes = 0U, BlobCompBytes = 0U;
  uint32_t HdrRawBytes = 0U, HdrCompBytes = 0U, IRRawBytes = 0U, IRCompBytes = 0U;
  std::memcpy(&BlobCount, PayloadData + 0U, 4U);
  std::memcpy(&BlobRawBytes, PayloadData + 4U, 4U);
  std::memcpy(&BlobCompBytes, PayloadData + 8U, 4U);
  std::memcpy(&HdrRawBytes, PayloadData + 12U, 4U);
  std::memcpy(&HdrCompBytes, PayloadData + 16U, 4U);
  std::memcpy(&IRRawBytes, PayloadData + 20U, 4U);
  std::memcpy(&IRCompBytes, PayloadData + 24U, 4U);
  const uint8_t IRMode = PayloadData[28U];
  if (IRMode > 1U || PayloadData[29U] != 0U || PayloadData[30U] != 0U || PayloadData[31U] != 0U ||
      BlobCount > kMaxPortableBatchEntries * 2U ||
      HdrRawBytes != static_cast<size_t>(EntryCount) * kHdrRecBytes) {
    return false;
  }
  // Strict bomb guards BEFORE allocating any decompression buffer!
  if (MaxTotalBytes_ > std::numeric_limits<size_t>::max() / 2U ||
      BlobRawBytes > MaxTotalBytes_ * 2U ||
      IRRawBytes > MaxTotalBytes_ * 2U ||
      BlobCompBytes < sizeof(uint64_t) || HdrCompBytes < sizeof(uint64_t)) {
    return false;
  }
  const size_t Rem = PayloadSize - kSecHdrBytes;
  if (BlobCompBytes > Rem || HdrCompBytes > Rem - BlobCompBytes ||
      IRCompBytes != Rem - BlobCompBytes - HdrCompBytes) {
    return false;
  }
  const uint8_t* BlobCompPtr = PayloadData + kSecHdrBytes;
  const uint8_t* HdrCompPtr = BlobCompPtr + BlobCompBytes;
  const uint8_t* IRCompPtr = HdrCompPtr + HdrCompBytes;

  LastImportAudit_ = {};
  LastImportAudit_.ChecksumMs = LastImportChecksumMs_;
  auto TD0 = std::chrono::steady_clock::now();
  uint64_t StoredBlobRaw = 0ULL, StoredHdrRaw = 0ULL;
  std::memcpy(&StoredBlobRaw, BlobCompPtr, 8U);
  std::memcpy(&StoredHdrRaw, HdrCompPtr, 8U);
  if (StoredBlobRaw != BlobRawBytes || StoredHdrRaw != HdrRawBytes) {
    return false;
  }
  auto EnsureImpBuf = [](std::unique_ptr<uint8_t[]>& Buf, size_t& Cap, size_t Need) -> uint8_t* {
    if (Need == 0U) { return nullptr; }
    if (Need > Cap) {
      Buf.reset(new uint8_t[Need]);
      Cap = Need;
    }
    return Buf.get();
  };
  uint8_t* BlobRawPtr = EnsureImpBuf(ImportBlobRawScratch_, ImportBlobRawCap_, BlobRawBytes);
  if (!DecompressLZ77Raw(BlobCompPtr, BlobCompBytes, BlobRawBytes, BlobRawPtr)) {
    return false;
  }
  uint8_t* HdrRawPtr = EnsureImpBuf(ImportHdrRawScratch_, ImportHdrRawCap_, HdrRawBytes);
  if (!DecompressLZ77Raw(HdrCompPtr, HdrCompBytes, HdrRawBytes, HdrRawPtr)) {
    return false;
  }
  const uint8_t* IRPtr = nullptr;
  if (IRMode == 0U) {
    if (IRCompBytes != IRRawBytes) {
      return false;
    }
    IRPtr = IRCompPtr;
  } else {
    uint8_t* IRDecompPtr = EnsureImpBuf(ImportIRDecompScratch_, ImportIRDecompCap_, IRRawBytes);
    if (!DecompressCanonicalHuffRaw(IRCompPtr, IRCompBytes, IRRawBytes, IRDecompPtr)) {
      return false;
    }
    IRPtr = IRDecompPtr;
  }
  LastImportAudit_.HuffDecodeMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TD0).count() / 1e6;

  // Zero-Flat-copy direct section import into ImportBatchBlobPoolCore (Z3 W459).
  // Z3 W495: forward deferred ParallelHash4 checksum context for RawFast (IRMode==0).
  const size_t RawPrefixBytes = kSecHdrBytes + static_cast<size_t>(BlobCompBytes) + static_cast<size_t>(HdrCompBytes);
  const uint64_t* ForwardP4 = (DeferredP4Checksum != nullptr && IRMode == 0U) ? DeferredP4Checksum : nullptr;
  return ImportBatchBlobPoolCore(
      EntryCount, BlobCount,
      BlobRawPtr, BlobRawBytes,
      HdrRawPtr, HdrRawBytes,
      IRPtr, IRRawBytes,
      /*InlineIR=*/false, OutImportedCount, OverrideSessionId,
      ForwardP4, ForwardP4 ? PayloadData : nullptr, ForwardP4 ? PayloadSize : 0U, ForwardP4 ? RawPrefixBytes : 0U);
}

bool ColdProbeFallbackReuseSession::ImportBatchBlobPool(
    uint32_t EntryCount,
    const uint8_t* PayloadData,
    size_t PayloadSize,
    size_t* OutImportedCount,
    uint64_t OverrideSessionId) {
  if (PayloadSize < sizeof(uint32_t)) {
    return false;
  }
  uint32_t BlobCount = 0U;
  std::memcpy(&BlobCount, PayloadData, sizeof(BlobCount));
  if (BlobCount > kMaxPortableBatchEntries * 2U) {
    return false;
  }
  return ImportBatchBlobPoolCore(
      EntryCount, BlobCount,
      PayloadData + sizeof(uint32_t), PayloadSize - sizeof(uint32_t),
      nullptr, 0U, nullptr, 0U,
      /*InlineIR=*/true, OutImportedCount, OverrideSessionId);
}

bool ColdProbeFallbackReuseSession::ImportBatchBlobPoolCore(
    uint32_t EntryCount,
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
    const uint64_t* DeferredP4Checksum,
    const uint8_t* RawPayloadData,
    size_t RawPayloadSize,
    size_t RawPrefixBytes) {
  size_t BOff = 0U;
  struct ParsedBlob {
    const uint8_t* Ptr {nullptr};
    uint32_t Len {0};
    uint64_t Hash {0};
  };
  auto THash0 = std::chrono::steady_clock::now();
  std::vector<ParsedBlob> Blobs(BlobCount);
  for (uint32_t B = 0U; B < BlobCount; ++B) {
    if (BlobSize - BOff < sizeof(uint32_t) + sizeof(uint64_t)) {
      return false;
    }
    uint32_t Len = 0U;
    uint64_t Hash = 0ULL;
    std::memcpy(&Len, BlobData + BOff, sizeof(Len));
    BOff += sizeof(Len);
    std::memcpy(&Hash, BlobData + BOff, sizeof(Hash));
    BOff += sizeof(Hash);
    if (Len == 0U || Len > CapturedIRListSnapshot::kMaxDataBytes || BlobSize - BOff < Len) {
      return false;
    }
    const uint8_t* Ptr = BlobData + BOff;
    BOff += Len;
    if (ColdFrontendReuseCache::HashGuestBytes64(Ptr, Len) != Hash) {
      return false;
    }
    Blobs[B] = {Ptr, Len, Hash};
  }
  LastImportAudit_.HashMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - THash0).count() / 1e6;
  auto TP10 = std::chrono::steady_clock::now();
  const uint8_t* EntHdrBase = InlineIR ? (BlobData + BOff) : HdrData;
  const size_t EntHdrSize = InlineIR ? (BlobSize - BOff) : HdrSize;
  if (!InlineIR && BOff != BlobSize) {
    return false;
  }
  size_t Off = 0U;
  size_t IROff = 0U;
  constexpr size_t kHdrRecBytes = sizeof(PortableEntryHeader) + 16U;
  Pass1MasksScratch_.assign(EntryCount, CapturedIRListSnapshot::kRebindMaskNone);
  auto& Pass1Masks = Pass1MasksScratch_;
  alignas(16) uint8_t StackData[2048];
  alignas(16) uint8_t StackList[2048];
  CapturedIRListSnapshot::AlignedBuffer HeapData;
  size_t HeapDataCap = 0U;
  CapturedIRListSnapshot::AlignedBuffer HeapList;
  size_t HeapListCap = 0U;
  bool NeedAnyBlobPool = false;

  // Z3 W483: atomic chunked 64 KiB brk-warm slab raw-import fast path!
  // Keeps every chunk <=64 KiB (below glibc's 128 KiB M_MMAP_THRESHOLD) so raw
  // imports avoid kernel mmap/zero-fill/page-fault storms while eliminating
  // StackData/StackList double-copy, ~8.5x fewer allocations, and zero Pass-2 memcpy.
  constexpr size_t kSlabChunkBytes = 64U * 1024U;
  bool UseSlab = false;
  struct PendingSlabChunk {
    CapturedIRListSnapshot::AlignedBuffer Buf {};
    size_t AllocBytes {0};
    size_t UsedBytes {0};
  };
  std::vector<PendingSlabChunk> PendingChunks;
  std::vector<uint32_t> EntryChunkIdx;
  std::vector<size_t> EntryChunkOff;
  if (!InlineIR && !EnableInMemoryLZ_ && EntryCount >= 16U &&
      EntHdrSize == static_cast<size_t>(EntryCount) * kHdrRecBytes) {
    bool OkScan = true;
    size_t ScanOff = 0U;
    size_t ScanIROff = 0U;
    size_t SumSlab = 0U;
    for (uint32_t I = 0U; I < EntryCount; ++I) {
      PortableEntryHeader EH {};
      std::memcpy(&EH, EntHdrBase + ScanOff, sizeof(EH));
      uint32_t P1Id = 0U, P2Id = 0U, IRWireLen = 0U;
      std::memcpy(&P1Id, EntHdrBase + ScanOff + sizeof(EH), 4U);
      std::memcpy(&P2Id, EntHdrBase + ScanOff + sizeof(EH) + 4U, 4U);
      std::memcpy(&IRWireLen, EntHdrBase + ScanOff + sizeof(EH) + 8U, 4U);
      const uint8_t IRIsLZ = EntHdrBase[ScanOff + sizeof(EH) + 12U];
      ScanOff += kHdrRecBytes;
      if (IRIsLZ != 0U || EH.Page1SpanBytes == 0U ||
          EH.Page1SpanBytes > CapturedIRListSnapshot::kMaxDataBytes ||
          EH.Page2SpanBytes > CapturedIRListSnapshot::kMaxDataBytes ||
          EH.DataSize == 0U || EH.DataSize > CapturedIRListSnapshot::kMaxDataBytes ||
          EH.ListSize == 0U || EH.ListSize > CapturedIRListSnapshot::kMaxListBytes ||
          P1Id >= BlobCount ||
          (EH.Page2SpanBytes > 0U && P2Id >= BlobCount) ||
          (EH.Page2SpanBytes == 0U && P2Id != kInvalidSlotIdx)) {
        OkScan = false; break;
      }
      const size_t RawIRLen = static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize);
      if (IRWireLen != RawIRLen || IRSize - ScanIROff < IRWireLen) {
        OkScan = false; break;
      }
      ScanIROff += IRWireLen;
      const size_t TotalGuest = static_cast<size_t>(EH.Page1SpanBytes) + static_cast<size_t>(EH.Page2SpanBytes);
      const size_t DataOff = AlignUp16(TotalGuest);
      const size_t ListOff = DataOff + AlignUp16(static_cast<size_t>(EH.DataSize));
      const size_t AlignedNeed = AlignUp16(ListOff + static_cast<size_t>(EH.ListSize));
      if (AlignedNeed > MaxTotalBytes_ || SumSlab > MaxTotalBytes_ - AlignedNeed) {
        OkScan = false; break;
      }
      SumSlab += AlignedNeed;
    }
    if (OkScan && ScanIROff == IRSize && SumSlab > 0U) {
      UseSlab = true;
      PendingChunks.reserve((SumSlab + kSlabChunkBytes - 1U) / kSlabChunkBytes + 2U);
      EntryChunkIdx.resize(EntryCount);
      EntryChunkOff.resize(EntryCount);
    }
  }

  // Z3 W495: fuse ParallelHash4Streamer into single-pass UseSlab copy when deferred;
  // fall back immediately to eager full-payload verify if UseSlab is unavailable.
  ParallelHash4Streamer ImportHS(RawPayloadSize);
  bool UseDeferredP4 = false;
  if (DeferredP4Checksum != nullptr) {
    auto TP40 = std::chrono::steady_clock::now();
    if (UseSlab && RawPayloadData != nullptr && RawPrefixBytes <= RawPayloadSize &&
        RawPayloadSize - RawPrefixBytes == IRSize) {
      ImportHS.UpdateOnly(RawPayloadData, RawPrefixBytes);
      UseDeferredP4 = true;
      LastImportAudit_.ChecksumMs +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TP40).count() / 1e6;
    } else {
      const uint64_t Actual = HashParallel4Bytes64(RawPayloadData, RawPayloadSize);
      LastImportAudit_.ChecksumMs +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TP40).count() / 1e6;
      if (Actual != *DeferredP4Checksum) {
        return false;
      }
    }
  }

  // Pass 1: validate ALL entries atomically BEFORE mutating *this.
  for (uint32_t I = 0U; I < EntryCount; ++I) {
    if (EntHdrSize - Off < kHdrRecBytes) {
      return false;
    }
    PortableEntryHeader EH {};
    std::memcpy(&EH, EntHdrBase + Off, sizeof(EH));
    Off += sizeof(EH);
    uint32_t P1Id = kInvalidSlotIdx, P2Id = kInvalidSlotIdx, IRWireLen = 0U;
    std::memcpy(&P1Id, EntHdrBase + Off, sizeof(P1Id)); Off += sizeof(P1Id);
    std::memcpy(&P2Id, EntHdrBase + Off, sizeof(P2Id)); Off += sizeof(P2Id);
    std::memcpy(&IRWireLen, EntHdrBase + Off, sizeof(IRWireLen)); Off += sizeof(IRWireLen);
    const uint8_t IRIsLZ = EntHdrBase[Off];
    if (IRIsLZ > 1U || EntHdrBase[Off + 1U] != 0U || EntHdrBase[Off + 2U] != 0U ||
        EntHdrBase[Off + 3U] != 0U) {
      return false;
    }
    Off += 4U;
    const uint8_t* IRWirePtr = nullptr;
    if (InlineIR) {
      if (EntHdrSize - Off < IRWireLen) {
        return false;
      }
      IRWirePtr = EntHdrBase + Off;
      Off += IRWireLen;
    } else {
      if (IRSize - IROff < IRWireLen) {
        return false;
      }
      IRWirePtr = IRData + IROff;
      IROff += IRWireLen;
    }

    const bool HasDowngraded = (EH.Flags & kPEFlagDowngraded) != 0U;
    if (EH.EntryMagic != kPortableEntryMagic || EH.Reserved2 != 0U ||
        (!HasDowngraded && EH.Reserved != 0U) ||
        (HasDowngraded && (EH.Reserved == 0U || EH.MaxInstructions >= EH.Reserved ||
                           (EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U)) ||
        (EH.Flags & ~kPEFlagAllValid) != 0U || EH.RegionKind > 2U) {
      return false;
    }
    const auto Kind = static_cast<FrontendRegionKind>(EH.RegionKind);
    const bool HasPage2 = (EH.Flags & kPEFlagHasPage2) != 0U;
    const bool EnableMb = (EH.Flags & kPEFlagEnableMultiblock) != 0U;
    const bool MbClosed = (EH.Flags & kPEFlagMultiblockClosed) != 0U;
    const bool BudgetSafe = (EH.Flags & kPEFlagBudgetContextSafe) != 0U;
    const bool WasPostRA = (EH.Flags & kPEFlagWasPostRA) != 0U;
    const bool HasPartial = (EH.Flags & kPEFlagHasTrailingPartialInsn) != 0U;
    if ((Kind == FrontendRegionKind::MultiBlockJIT && !EnableMb) ||
        (Kind != FrontendRegionKind::MultiBlockJIT && EnableMb) ||
        EH.RegionCodeSize == 0U || EH.Page1SpanBytes == 0U ||
        EH.Page1SpanBytes > CapturedIRListSnapshot::kMaxDataBytes ||
        EH.Page1SpanOffset > EH.RegionCodeSize ||
        EH.Page1SpanBytes > EH.RegionCodeSize - EH.Page1SpanOffset) {
      return false;
    }
    if (P1Id >= BlobCount || Blobs[P1Id].Len != EH.Page1SpanBytes ||
        Blobs[P1Id].Hash != EH.BytesHash) {
      return false;
    }
    if (!HasPage2) {
      if (EH.Page2Base != 0ULL || EH.Page2Size != 0U ||
          EH.Page2SpanOffset != 0U || EH.Page2SpanBytes != 0U ||
          P2Id != kInvalidSlotIdx || EH.Page2BytesHash != 0ULL) {
        return false;
      }
    } else if (EH.Page2SpanBytes > 0U) {
      if (P2Id >= BlobCount || Blobs[P2Id].Len != EH.Page2SpanBytes ||
          Blobs[P2Id].Hash != EH.Page2BytesHash) {
        return false;
      }
    } else if (P2Id != kInvalidSlotIdx || EH.Page2BytesHash != 0ULL) {
      return false;
    }
    if (EH.DataSize == 0U || EH.ListSize == 0U ||
        EH.DataSize > CapturedIRListSnapshot::kMaxDataBytes ||
        EH.ListSize > CapturedIRListSnapshot::kMaxListBytes) {
      return false;
    }
    const size_t RawIRLen = static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize);
    if (RawIRLen > MaxTotalBytes_) {
      return false;
    }
    const uint8_t* RawD = nullptr;
    const uint8_t* RawL = nullptr;
    if (IRIsLZ) {
      if (EnableInMemoryLZ_ && RawIRLen >= MinLZRawBytes_ &&
          static_cast<uint64_t>(IRWireLen) * 100ULL <=
              static_cast<uint64_t>(RawIRLen) * static_cast<uint64_t>(MaxLZCompPct_)) {
        NeedAnyBlobPool = true;
      }
      if (IRWireLen < sizeof(uint64_t)) {
        return false;
      }
      uint64_t StoredRawLen = 0ULL;
      std::memcpy(&StoredRawLen, IRWirePtr, sizeof(StoredRawLen));
      if (StoredRawLen != static_cast<uint64_t>(RawIRLen)) {
        return false;
      }
      if (RawIRLen > InMemLZScratchCap_) {
        InMemLZScratch_.reset(new uint8_t[RawIRLen]);
        InMemLZScratchCap_ = RawIRLen;
      }
      if (!DecompressLZ77Raw(IRWirePtr, IRWireLen, RawIRLen, InMemLZScratch_.get())) {
        return false;
      }
      RawD = InMemLZScratch_.get();
      RawL = InMemLZScratch_.get() + EH.DataSize;
    } else {
      if (IRWireLen != RawIRLen) {
        return false;
      }
      RawD = IRWirePtr;
      RawL = IRWirePtr + EH.DataSize;
    }
    uint8_t* AlignD = nullptr;
    uint8_t* AlignL = nullptr;
    auto TP1C0 = std::chrono::steady_clock::now();
    if (UseSlab) {
      const size_t TotalGuest = static_cast<size_t>(EH.Page1SpanBytes) + static_cast<size_t>(EH.Page2SpanBytes);
      const size_t DataOff = AlignUp16(TotalGuest);
      const size_t ListOff = DataOff + AlignUp16(static_cast<size_t>(EH.DataSize));
      const size_t AlignedNeed = AlignUp16(ListOff + static_cast<size_t>(EH.ListSize));
      if (PendingChunks.empty() ||
          PendingChunks.back().AllocBytes - PendingChunks.back().UsedBytes < AlignedNeed) {
        PendingSlabChunk C {};
        const size_t NewChunkBytes = std::max<size_t>(kSlabChunkBytes, AlignedNeed);
        if (!EnsureAlignedCapacity(C.Buf, C.AllocBytes, NewChunkBytes)) {
          return false;
        }
        PendingChunks.push_back(std::move(C));
      }
      const uint32_t CIdx = static_cast<uint32_t>(PendingChunks.size() - 1U);
      auto& CurChunk = PendingChunks.back();
      const size_t COff = CurChunk.UsedBytes;
      CurChunk.UsedBytes += AlignedNeed;
      EntryChunkIdx[I] = CIdx;
      EntryChunkOff[I] = COff;
      uint8_t* SBase = CurChunk.Buf.get() + COff;
      std::memcpy(SBase, Blobs[P1Id].Ptr, EH.Page1SpanBytes);
      if (P2Id != kInvalidSlotIdx) {
        std::memcpy(SBase + EH.Page1SpanBytes, Blobs[P2Id].Ptr, EH.Page2SpanBytes);
      }
      AlignD = SBase + DataOff;
      AlignL = SBase + ListOff;
      if (UseDeferredP4) {
        if (AlignUp16(EH.DataSize) == EH.DataSize) {
          ImportHS.CopyAndUpdate(AlignD, RawD, static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize));
        } else {
          ImportHS.CopyAndUpdate(AlignD, RawD, EH.DataSize);
          ImportHS.CopyAndUpdate(AlignL, RawL, EH.ListSize);
        }
      } else if (AlignUp16(EH.DataSize) == EH.DataSize) {
        std::memcpy(AlignD, RawD, static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize));
      } else {
        std::memcpy(AlignD, RawD, EH.DataSize);
        std::memcpy(AlignL, RawL, EH.ListSize);
      }
    } else {
      if ((reinterpret_cast<uintptr_t>(RawD) % alignof(FEXCore::IR::IROp_Header)) == 0U) {
        AlignD = const_cast<uint8_t*>(RawD);
      } else if (EH.DataSize <= sizeof(StackData)) {
        std::memcpy(StackData, RawD, EH.DataSize); AlignD = StackData;
      } else if (EnsureAlignedCapacity(HeapData, HeapDataCap, EH.DataSize)) {
        std::memcpy(HeapData.get(), RawD, EH.DataSize); AlignD = HeapData.get();
      } else {
        return false;
      }
      if ((reinterpret_cast<uintptr_t>(RawL) % alignof(FEXCore::IR::OrderedNode)) == 0U) {
        AlignL = const_cast<uint8_t*>(RawL);
      } else if (EH.ListSize <= sizeof(StackList)) {
        std::memcpy(StackList, RawL, EH.ListSize); AlignL = StackList;
      } else if (EnsureAlignedCapacity(HeapList, HeapListCap, EH.ListSize)) {
        std::memcpy(HeapList.get(), RawL, EH.ListSize); AlignL = HeapList.get();
      } else {
        return false;
      }
    }
    auto TP1C1 = std::chrono::steady_clock::now();
    LastImportAudit_.Pass1CopyMs +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(TP1C1 - TP1C0).count() / 1e6;
    if (!ValidateBufferGeometry(reinterpret_cast<uintptr_t>(AlignD), EH.DataSize,
                                reinterpret_cast<uintptr_t>(AlignL), EH.ListSize)) {
      return false;
    }
    FEXCore::IR::IRListView View(AlignD, AlignL, EH.DataSize, EH.ListSize);
    if (View.GetHeader() == nullptr || View.PostRA() != WasPostRA) {
      return false;
    }
    if (EH.ProducerMaxInstructions != 0U &&
        (EH.ProducerMaxInstructions != 32U ||
         Kind != FrontendRegionKind::SingleBlockColdProbe ||
         EnableMb || EH.MaxInstructions != 32U ||
         !BudgetSafe || !MbClosed || !WasPostRA || HasPartial ||
         EH.DecodedInstructions == 0U || EH.DecodedInstructions >= 32U ||
         !CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
              View, EH.BasePC, EH.RegionCodeSize, HasPage2)
              .TerminalExitForBudgetProof)) {
      return false;
    }
    if (EnableDiffPCIndex_ && (EH.Flags & kPEFlagCompat32) == 0U &&
        !HasPartial && EH.CallSiteInsns == 0U) {
      Pass1Masks[I] = CapturedIRListSnapshot::ComputeRebindPolicyMaskFromView(
          View, EH.EntryPC, Kind == FrontendRegionKind::MultiBlockJIT, HasPage2,
          EnablePieSyscallRebind_);
    }
    LastImportAudit_.Pass1AnalyzeMs +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TP1C1).count() / 1e6;
  }
  if (Off != EntHdrSize || (!InlineIR && IROff != IRSize)) {
    return false;
  }
  // Z3 W495: fail-closed streaming checksum verification STRICTLY BEFORE any mutation to *this!
  if (UseDeferredP4) {
    auto TP4F0 = std::chrono::steady_clock::now();
    const uint64_t Actual = ImportHS.Finalize();
    LastImportAudit_.ChecksumMs +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TP4F0).count() / 1e6;
    if (Actual != *DeferredP4Checksum) {
      return false;
    }
  }
  LastImportAudit_.Pass1ValidateMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TP10).count() / 1e6;

  std::vector<uint32_t> ChunkSlabIdx;
  std::vector<const uint8_t*> ChunkBasePtr;
  if (UseSlab) {
    ChunkSlabIdx.resize(PendingChunks.size());
    ChunkBasePtr.resize(PendingChunks.size());
    for (size_t CI = 0U; CI < PendingChunks.size(); ++CI) {
      uint32_t SIdx = kInvalidSlotIdx;
      if (!ImportSlabFree_.empty()) {
        SIdx = ImportSlabFree_.back();
        ImportSlabFree_.pop_back();
      } else {
        SIdx = static_cast<uint32_t>(ImportSlabs_.size());
        ImportSlabs_.emplace_back();
      }
      auto& SL = ImportSlabs_[SIdx];
      SL.Buf = std::move(PendingChunks[CI].Buf);
      SL.Bytes = PendingChunks[CI].AllocBytes;
      SL.RefCount = 0U;
      ImportSlabBytes_ += SL.Bytes;
      ChunkSlabIdx[CI] = SIdx;
      ChunkBasePtr[CI] = SL.Buf.get();
    }
  }

  // Pass 2: pre-size index/slot/pool capacity once (eliminates repeated 2x
  // rehash storms on 2K-6K imports — Z3 W470) and intern each unique blob ONCE
  // in O(1) using reusable BlobHTScratch_ / LocalPoolScratch_ — SKIPPING
  // GuestBlobPool_ completely when no entry uses DirectLZ (Z3 W478)!
  ReserveIndexCapacityForBatch(EntryCount);
  auto TBI0 = std::chrono::steady_clock::now();
  auto& LocalPool = LocalPoolScratch_;
  if (NeedAnyBlobPool) {
    if (GuestBlobPool_.capacity() < GuestBlobPool_.size() + BlobCount) {
      GuestBlobPool_.reserve(GuestBlobPool_.size() + BlobCount);
    }
    LocalPool.assign(BlobCount, kInvalidSlotIdx);
    const size_t NeedSlots = (GuestBlobPool_.size() + BlobCount + 16U) * 2U;
    size_t Cap = 64U;
    while (Cap < NeedSlots) { Cap <<= 1; }
    const size_t Mask = Cap - 1U;
    BlobHTScratch_.assign(Cap, kInvalidSlotIdx);
    auto& BlobHT = BlobHTScratch_;
    auto HTInsert = [&](uint32_t PoolIdx, uint64_t H) noexcept {
      size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(H)) & Mask;
      while (BlobHT[Pos] != kInvalidSlotIdx) { Pos = (Pos + 1U) & Mask; }
      BlobHT[Pos] = PoolIdx;
    };
    if (!GuestBlobPool_.empty()) {
      for (uint32_t P = 0U; P < static_cast<uint32_t>(GuestBlobPool_.size()); ++P) {
        if (GuestBlobPool_[P].RefCount > 0U) {
          HTInsert(P, GuestBlobPool_[P].Hash);
        }
      }
    }
    for (uint32_t B = 0U; B < BlobCount; ++B) {
      const auto& BL = Blobs[B];
      uint32_t Found = kInvalidSlotIdx;
      size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(BL.Hash)) & Mask;
      while (BlobHT[Pos] != kInvalidSlotIdx) {
        const uint32_t Cand = BlobHT[Pos];
        auto& E = GuestBlobPool_[Cand];
        if (E.RefCount > 0U && E.Hash == BL.Hash && E.Len == BL.Len &&
            std::memcmp(E.Bytes.get(), BL.Ptr, BL.Len) == 0) {
          Found = Cand;
          ++E.RefCount;
          break;
        }
        Pos = (Pos + 1U) & Mask;
      }
      if (Found == kInvalidSlotIdx) {
        if (!GuestBlobFree_.empty()) {
          Found = GuestBlobFree_.back(); GuestBlobFree_.pop_back();
        } else {
          Found = static_cast<uint32_t>(GuestBlobPool_.size()); GuestBlobPool_.emplace_back();
        }
        auto& E = GuestBlobPool_[Found];
        E.Hash = BL.Hash; E.Len = BL.Len; E.RefCount = 1U;
        E.Bytes.reset(new uint8_t[BL.Len]);
        std::memcpy(E.Bytes.get(), BL.Ptr, BL.Len);
        GuestBlobPoolBytes_ += BL.Len;
        TotalStorageBytes_ += BL.Len;
        BlobHT[Pos] = Found;
      }
      LocalPool[B] = Found;
    }
  }
  LastImportAudit_.BlobInternMs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TBI0).count() / 1e6;
  Off = 0U;
  IROff = 0U;
  for (uint32_t I = 0U; I < EntryCount; ++I) {
    PortableEntryHeader EH {};
    std::memcpy(&EH, EntHdrBase + Off, sizeof(EH)); Off += sizeof(EH);
    uint32_t P1Id = kInvalidSlotIdx, P2Id = kInvalidSlotIdx, IRWireLen = 0U;
    std::memcpy(&P1Id, EntHdrBase + Off, sizeof(P1Id)); Off += sizeof(P1Id);
    std::memcpy(&P2Id, EntHdrBase + Off, sizeof(P2Id)); Off += sizeof(P2Id);
    std::memcpy(&IRWireLen, EntHdrBase + Off, sizeof(IRWireLen)); Off += sizeof(IRWireLen);
    const uint8_t IRIsLZ = EntHdrBase[Off]; Off += 4U;
    const uint8_t* IRWirePtr = nullptr;
    if (InlineIR) {
      IRWirePtr = EntHdrBase + Off; Off += IRWireLen;
    } else {
      IRWirePtr = IRData + IROff; IROff += IRWireLen;
    }

    const auto Kind = static_cast<FrontendRegionKind>(EH.RegionKind);
    const bool HasPage2 = (EH.Flags & kPEFlagHasPage2) != 0U;
    const bool EnableMb = (EH.Flags & kPEFlagEnableMultiblock) != 0U;
    const uint64_t EffSession = (OverrideSessionId != 0ULL) ? OverrideSessionId : EH.SessionId;
    const bool P1Sliced = (EH.Page1SpanOffset > 0U) || (EH.Page1SpanBytes < EH.RegionCodeSize);
    const bool P2Sliced = HasPage2 && (EH.Page2SpanBytes > 0U) &&
        ((EH.Page2SpanOffset > 0U) || (EH.Page2SpanBytes < EH.Page2Size));
    const size_t RawIRBytes = static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize);
    const bool DirectLZ = EnableInMemoryLZ_ && (IRIsLZ == 1U) &&
        RawIRBytes >= MinLZRawBytes_ &&
        (static_cast<uint64_t>(IRWireLen) * 100ULL <=
         static_cast<uint64_t>(RawIRBytes) * static_cast<uint64_t>(MaxLZCompPct_));
    const size_t TotalGuest = static_cast<size_t>(EH.Page1SpanBytes) + static_cast<size_t>(EH.Page2SpanBytes);
    const size_t DataOff = AlignUp16(TotalGuest);
    const size_t ListOff = DataOff + AlignUp16(static_cast<size_t>(EH.DataSize));
    const size_t NeedBytes = DirectLZ ? static_cast<size_t>(IRWireLen) : (ListOff + EH.ListSize);

    uint32_t Target = kInvalidSlotIdx;
    bool ReplacingExisting = false;
    uint64_t OldEntryPC = EH.EntryPC;
    if (ActiveCount_ > 0U && !PcIndex_.empty() && MayContainEntryPC(EH.EntryPC)) {
      const size_t Mask = PcIndex_.size() - 1U;
      for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(EH.EntryPC)) & Mask;
           PcIndex_[Pos] != kInvalidSlotIdx;
           Pos = (Pos + 1U) & Mask) {
        const uint32_t Idx = PcIndex_[Pos];
        const auto& K = Slots_[Idx].Data.Key;
        if (K.EntryPC == EH.EntryPC && K.BasePC == EH.BasePC &&
            K.SessionId == EffSession && K.GuestArch == EH.GuestArch &&
            K.AddressMode == EH.AddressMode && K.DispatchMode == EH.DispatchMode &&
            K.RegionKind == Kind && K.MaxInstructions == EH.MaxInstructions &&
            K.SnapshotLimitDowngradedFrom == ((EH.Flags & kPEFlagDowngraded) != 0U ? EH.Reserved : 0U) &&
            K.BudgetContextSafe == ((EH.Flags & kPEFlagBudgetContextSafe) != 0U) &&
            K.BudgetMemoryPages == EH.BudgetMemoryPages &&
            K.Compat32 == ((EH.Flags & kPEFlagCompat32) != 0U) &&
            K.EnableMultiblock == EnableMb &&
            K.MultiblockClosed == ((EH.Flags & kPEFlagMultiblockClosed) != 0U) &&
            K.EnableTailChaining == ((EH.Flags & kPEFlagEnableTailChaining) != 0U) &&
            K.HoistFastMemHelpers == ((EH.Flags & kPEFlagHoistFastMemHelpers) != 0U) &&
            K.ElideStraightlineBudgetCheck == ((EH.Flags & kPEFlagElideStraightlineBudgetCheck) != 0U) &&
            K.InlineExternalTLB == ((EH.Flags & kPEFlagInlineExternalTLB) != 0U) &&
            K.ReadOnlyMemory == ((EH.Flags & kPEFlagReadOnlyMemory) != 0U) &&
            K.TrapFlagOrSingleStep == ((EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U) &&
            K.HasPage2 == HasPage2 && K.Page2Base == EH.Page2Base &&
            K.Page2Size == EH.Page2Size && K.CodePageEpoch == EH.CodePageEpoch &&
            K.PageAuthFlags == EH.PageAuthFlags) {
          Target = Idx; OldEntryPC = K.EntryPC; ReplacingExisting = true; break;
        }
      }
    }
    bool Evicted = false;
    size_t OldTargetBytes = 0U;
    if (Target == kInvalidSlotIdx) {
      if (ActiveCount_ >= MaxEntries_ ||
          (ActiveCount_ > 0U && (TotalStorageBytes_ >= MaxTotalBytes_ || NeedBytes > MaxTotalBytes_ - TotalStorageBytes_))) {
        Target = SelectEvictionVictim();
        const bool ByteEvict = (ActiveCount_ < MaxEntries_);
        OldEntryPC = Slots_[Target].Data.Key.EntryPC;
        OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
        TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
            ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
        Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
        Slots_[Target].ReuseToken = 0U;
        EvictHotForSlot(Target);
        ReleaseGuestBlob(Slots_[Target].P1PoolIdx);
        ReleaseGuestBlob(Slots_[Target].P2PoolIdx);
        ReleaseImportSlab(Slots_[Target].SlabIdx);
        Slots_[Target].Data.Snapshot.SlabBase = nullptr;
        IndexErase(Target, OldEntryPC);
        ++CacheStats_.Evictions; ++EvictsSinceBloomRefresh_;
        if (ByteEvict) { ++CacheStats_.ByteBudgetEvictions; }
        Evicted = true;
        MoveToFront(Target);
        while (ActiveCount_ > 1U && (TotalStorageBytes_ >= MaxTotalBytes_ || NeedBytes > MaxTotalBytes_ - TotalStorageBytes_)) {
          const uint32_t ExtraIdx = SelectEvictionVictim(Target);
          if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) { break; }
          IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
          ClearAndRecycleNoRebuild(ExtraIdx);
          ++CacheStats_.Evictions; ++EvictsSinceBloomRefresh_;
          ++CacheStats_.ByteBudgetEvictions;
        }
      } else {
        if (FreeHead_ != kInvalidSlotIdx) {
          Target = FreeHead_; FreeHead_ = Slots_[Target].Next;
        } else {
          Target = static_cast<uint32_t>(Slots_.size()); Slots_.emplace_back();
        }
        ++ActiveCount_;
        PushFrontActive(Target);
      }
      Slots_[Target].Active = true;
      Slots_[Target].ReuseToken = 0U;
    } else {
      OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
      TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
          ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
      Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
      Slots_[Target].ReuseToken = 0U;
      EvictHotForSlot(Target);
      ReleaseGuestBlob(Slots_[Target].P1PoolIdx);
      ReleaseGuestBlob(Slots_[Target].P2PoolIdx);
      ReleaseImportSlab(Slots_[Target].SlabIdx);
      Slots_[Target].Data.Snapshot.SlabBase = nullptr;
      MoveToFront(Target);
      while (ActiveCount_ > 1U && (TotalStorageBytes_ >= MaxTotalBytes_ || NeedBytes > MaxTotalBytes_ - TotalStorageBytes_)) {
        const uint32_t ExtraIdx = SelectEvictionVictim(Target);
        if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) { break; }
        IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
        ClearAndRecycleNoRebuild(ExtraIdx);
        ++CacheStats_.Evictions; ++EvictsSinceBloomRefresh_;
        ++CacheStats_.ByteBudgetEvictions; Evicted = true;
      }
    }

    auto& Dst = Slots_[Target].Data;
    auto& S = Dst.Snapshot;
    auto TSC0 = std::chrono::steady_clock::now();
    if (UseSlab) {
      const uint32_t CI = EntryChunkIdx[I];
      const uint32_t SIdx = ChunkSlabIdx[CI];
      S.CompactStorage.reset();
      S.CompactCapacity = 0U;
      S.SlabBase = ChunkBasePtr[CI] + EntryChunkOff[I];
      Slots_[Target].SlabIdx = SIdx;
      ++ImportSlabs_[SIdx].RefCount;
      Slots_[Target].InMemLZBytes = 0U;
      S.DataOffset = DataOff;
      S.ListOffset = ListOff;
    } else {
      if (!EnsureAlignedCapacity(S.CompactStorage, S.CompactCapacity, NeedBytes)) {
        if (NeedAnyBlobPool) {
          for (uint32_t B = 0U; B < BlobCount; ++B) { ReleaseGuestBlob(LocalPool[B]); }
        }
        ClearAndRecycle(Target, OldEntryPC);
        return false;
      }
      S.SlabBase = nullptr;
      if (DirectLZ) {
        const uint32_t PP1 = LocalPool[P1Id];
        ++GuestBlobPool_[PP1].RefCount;
        Slots_[Target].P1PoolIdx = PP1;
        if (P2Id != kInvalidSlotIdx) {
          const uint32_t PP2 = LocalPool[P2Id];
          ++GuestBlobPool_[PP2].RefCount;
          Slots_[Target].P2PoolIdx = PP2;
        }
        std::memcpy(S.CompactStorage.get(), IRWirePtr, IRWireLen);
        Slots_[Target].InMemLZBytes = IRWireLen;
        S.DataOffset = 0U; S.ListOffset = 0U;
      } else {
        uint8_t* Base = S.CompactStorage.get();
        std::memcpy(Base, Blobs[P1Id].Ptr, EH.Page1SpanBytes);
        if (P2Id != kInvalidSlotIdx) {
          std::memcpy(Base + EH.Page1SpanBytes, Blobs[P2Id].Ptr, EH.Page2SpanBytes);
        }
        if (IRIsLZ) {
          const size_t RawIRLen = static_cast<size_t>(EH.DataSize) + static_cast<size_t>(EH.ListSize);
          if (!DecompressLZ77Raw(IRWirePtr, IRWireLen, RawIRLen, InMemLZScratch_.get())) {
            if (NeedAnyBlobPool) {
              for (uint32_t B = 0U; B < BlobCount; ++B) { ReleaseGuestBlob(LocalPool[B]); }
            }
            ClearAndRecycle(Target, OldEntryPC);
            return false;
          }
          std::memcpy(Base + DataOff, InMemLZScratch_.get(), EH.DataSize);
          std::memcpy(Base + ListOff, InMemLZScratch_.get() + EH.DataSize, EH.ListSize);
        } else {
          std::memcpy(Base + DataOff, IRWirePtr, EH.DataSize);
          std::memcpy(Base + ListOff, IRWirePtr + EH.DataSize, EH.ListSize);
        }
        Slots_[Target].InMemLZBytes = 0U;
        S.DataOffset = DataOff; S.ListOffset = ListOff;
      }
    }
    LastImportAudit_.SlotCopyMs +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TSC0).count() / 1e6;
    S.Data.reset(); S.DataCapacity = 0U;
    S.ListData.reset(); S.ListCapacity = 0U;
    S.GuestBytesSize = EH.Page1SpanBytes;
    S.Page2BytesSize = EH.Page2SpanBytes;
    S.CompactUsedBytes = NeedBytes;
    S.DataSize = EH.DataSize;
    S.ListSize = EH.ListSize;
    S.WasPostRA = (EH.Flags & kPEFlagWasPostRA) != 0U;
    S.DecodedInstructions = EH.DecodedInstructions;
    S.DecodedBytes = EH.DecodedBytes;
    S.ExactExceptionBoundaryPC = EH.ExactExceptionBoundaryPC;
    S.PageAuthFlags = EH.PageAuthFlags;
    S.HasTrailingPartialInsn = (EH.Flags & kPEFlagHasTrailingPartialInsn) != 0U;
    S.CodePageEpoch = EH.CodePageEpoch;
    S.SessionId = EffSession;
    S.VerifiedSnapshotReads = EH.VerifiedSnapshotReads;
    S.VerifiedMarkerCount = EH.VerifiedMarkerCount;
    S.MultiblockClosed = (EH.Flags & kPEFlagMultiblockClosed) != 0U;
    S.ProducerMaxInstructions = EH.ProducerMaxInstructions;
    S.CallSiteInsns = EH.CallSiteInsns;
    S.CallSiteBytes = EH.CallSiteBytes;
    S.CallSiteTarget = EH.CallSiteTarget;
    S.SnapshotMarkerFlags = EH.SnapshotMarkerFlags;
    TotalStorageBytes_ += NeedBytes;

    const bool PageShapeChanged = ReplacingExisting &&
        (Dst.Key.RegionCodeSize != EH.RegionCodeSize || Dst.Key.HasPage2 != HasPage2 ||
         Dst.Key.Page2Base != EH.Page2Base || Dst.Key.Page2Size != EH.Page2Size);
    Dst.Key.GuestArch = EH.GuestArch; Dst.Key.EntryPC = EH.EntryPC; Dst.Key.BasePC = EH.BasePC;
    Dst.Key.RegionCodeSize = EH.RegionCodeSize; Dst.Key.DecodedBytes = EH.DecodedBytes;
    Dst.Key.HasPage2 = HasPage2; Dst.Key.Page2Base = EH.Page2Base; Dst.Key.Page2Size = EH.Page2Size;
    Dst.Key.GuestBytes.clear();
    Dst.Key.MaxInstructions = EH.MaxInstructions;
    Dst.Key.SnapshotLimitDowngradedFrom = ((EH.Flags & kPEFlagDowngraded) != 0U) ? EH.Reserved : 0U;
    Dst.Key.BudgetContextSafe = (EH.Flags & kPEFlagBudgetContextSafe) != 0U;
    Dst.Key.BudgetMemoryPages = EH.BudgetMemoryPages;
    Dst.Key.Compat32 = (EH.Flags & kPEFlagCompat32) != 0U;
    Dst.Key.EnableMultiblock = EnableMb; Dst.Key.MultiblockClosed = S.MultiblockClosed;
    Dst.Key.EnableTailChaining = (EH.Flags & kPEFlagEnableTailChaining) != 0U;
    Dst.Key.HoistFastMemHelpers = (EH.Flags & kPEFlagHoistFastMemHelpers) != 0U;
    Dst.Key.ElideStraightlineBudgetCheck = (EH.Flags & kPEFlagElideStraightlineBudgetCheck) != 0U;
    Dst.Key.InlineExternalTLB = (EH.Flags & kPEFlagInlineExternalTLB) != 0U;
    Dst.Key.ReadOnlyMemory = (EH.Flags & kPEFlagReadOnlyMemory) != 0U;
    Dst.Key.TrapFlagOrSingleStep = (EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U;
    Dst.Key.AddressMode = EH.AddressMode; Dst.Key.DispatchMode = EH.DispatchMode;
    Dst.Key.RegionKind = Kind; Dst.Key.CodePageEpoch = EH.CodePageEpoch;
    Dst.Key.PageAuthFlags = EH.PageAuthFlags; Dst.Key.SessionId = EffSession;

    if (ReplacingExisting && (Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE)) {
      if (Slots_[Target].PCRebindable) { ContentIndexErase(Target, Slots_[Target].ContentHash); }
      if (Slots_[Target].EntryByteLen > 0U) {
        const uint8_t OldT = Slots_[Target].PrefixTier;
        if (OldT >= 1U) { Prefix4IndexErase(Target, Slots_[Target].Prefix4Hash); }
        else if (ShortRebindableCount_ > 0U) { --ShortRebindableCount_; }
        if (TierCounts_[OldT] > 0U) {
          --TierCounts_[OldT];
          if (TierCounts_[OldT] == 0U) { ActiveLenClasses_ &= static_cast<uint8_t>(~(1U << OldT)); }
        }
        if (Slots_[Target].Data.Key.HasPage2 && !Slots_[Target].Data.Key.Compat32 && HasPage2Count_ > 0U) {
          --HasPage2Count_;
        }
      }
      Slots_[Target].PCRebindable = false; Slots_[Target].PCRebindablePIE = false;
      Slots_[Target].ContentHash = 0ULL; Slots_[Target].Prefix4Hash = 0ULL;
      Slots_[Target].Prefix4Bytes = 0U; Slots_[Target].EntryByteLen = 0U;
      Slots_[Target].PrefixTier = 0U; Slots_[Target].FirstByte = 0U;
    }
    Slots_[Target].Page1SpanSliced = P1Sliced; Slots_[Target].Page2SpanSliced = P2Sliced;
    Slots_[Target].Page1SpanOffset = EH.Page1SpanOffset; Slots_[Target].Page2SpanOffset = EH.Page2SpanOffset;
    Slots_[Target].BytesHash = EH.BytesHash; Slots_[Target].Page2BytesHash = EH.Page2BytesHash;
    Slots_[Target].InsertSeq = NextInsertSeq_++; Slots_[Target].RawPrefixHash = 0ULL;
    S.ProvenRebindPolicyMask = Pass1Masks[I];
    S.ProvenRebindSourcePC = (Pass1Masks[I] != CapturedIRListSnapshot::kRebindMaskNone) ? EH.EntryPC : 0ULL;
    const bool InSpanInlinedOk =
        (S.CallSiteInsns != 0U) &&
        IsCallSiteFullyInVerifiedSpan(Dst.Key, S, EH.Page1SpanOffset, EH.Page2SpanOffset);
    if (EnableDiffPCIndex_ && !Dst.Key.Compat32 && !S.HasTrailingPartialInsn &&
        (S.CallSiteInsns == 0U || InSpanInlinedOk)) {
      const uint8_t Mask = Pass1Masks[I];
      const bool StrictOk = !InSpanInlinedOk &&
          ((Mask & CapturedIRListSnapshot::kRebindMaskStrict) != 0U);
      const bool PieOk = InSpanInlinedOk || (Mask != CapturedIRListSnapshot::kRebindMaskNone);
      if (StrictOk && !HasPage2) {
        Slots_[Target].PCRebindable = true;
        Slots_[Target].ContentHash = ComputeContentKeyHash(Dst.Key, EH.BytesHash, EH.Page1SpanBytes);
      }
      if (PieOk) {
        Slots_[Target].PCRebindablePIE = true;
        const uint64_t StoredStart = EH.BasePC + EH.Page1SpanOffset;
        if (EH.EntryPC >= StoredStart && (EH.EntryPC - StoredStart) < EH.Page1SpanBytes) {
          const size_t EntryRel = static_cast<size_t>(EH.EntryPC - StoredStart);
          const size_t Avail = EH.Page1SpanBytes - EntryRel;
          const uint8_t* EPtr = Blobs[P1Id].Ptr + EntryRel;
          const uint8_t Tier = ComputePrefixTier(Avail);
          Slots_[Target].FirstByte = EPtr[0];
          Slots_[Target].EntryByteLen = static_cast<uint8_t>((Avail > 16U) ? 16U : Avail);
          Slots_[Target].PrefixTier = Tier;
          ++TierCounts_[Tier]; ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
          if (Tier >= 1U) {
            const uint64_t PHash = HashPrefixBytes64(EPtr, TierPrefixLen(Tier));
            Slots_[Target].RawPrefixHash = PHash;
            Slots_[Target].Prefix4Bytes = PackPrefix4(EPtr, 4U);
            Slots_[Target].Prefix4Hash = ComputeTierPrefixModeHash(Tier, PHash, Dst.Key);
            if (Tier == 3U) { Bloom16KSet(RawPrefix16Bloom_, PHash); }
            else if (Tier == 2U) {
              const uint32_t R8 = static_cast<uint32_t>((PHash >> 52) & 4095U);
              RawPrefix8Bloom_[R8 >> 6] |= (1ULL << (R8 & 63U));
            } else {
              const uint32_t R4 = static_cast<uint32_t>((PHash >> 52) & 4095U);
              RawPrefix4Bloom_[R4 >> 6] |= (1ULL << (R4 & 63U));
            }
            Bloom16KSet(Prefix4Bloom_, Slots_[Target].Prefix4Hash);
          } else {
            ++ShortRebindableCount_;
            ShortFirstByteMask_[EPtr[0] >> 6] |= (1ULL << (EPtr[0] & 63U));
          }
          if (HasPage2 && !Dst.Key.Compat32 && ReplacingExisting) {
            ++HasPage2Count_;
            Page2ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
            if (Tier >= 1U) {
              const uint32_t P2B = Page2Prefix4Bit(Slots_[Target].Prefix4Bytes);
              Page2Prefix4Bloom_[P2B >> 6] |= (1ULL << (P2B & 63U));
            }
          }
        }
      }
    }
    Dst.MetaView.DecodedInstructions = S.DecodedInstructions;
    Dst.MetaView.DecodedBytes = S.DecodedBytes;
    Dst.MetaView.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    Dst.MetaView.PageAuthFlags = S.PageAuthFlags;
    Dst.MetaView.HasTrailingPartialInsn = S.HasTrailingPartialInsn;
    Dst.MetaView.WasPostRA = S.WasPostRA;
    Dst.MetaView.MultiblockClosed = S.MultiblockClosed;
    Dst.MetaView.ProducerMaxInstructions = S.ProducerMaxInstructions;
    Dst.MetaView.Payload.clear();

    auto TII0 = std::chrono::steady_clock::now();
    EnsureIndexCapacity();
    if (!ReplacingExisting) {
      IndexInsert(Target);
    } else {
      if (Slots_[Target].PCRebindable) { ContentIndexInsert(Target); }
      if ((Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE) &&
          Slots_[Target].PrefixTier >= 1U) {
        Prefix4IndexInsert(Target);
      }
    }
    if (Evicted || PageShapeChanged) {
      const size_t RefreshThresh = (MaxEntries_ / 2U > 64U) ? (MaxEntries_ / 2U) : 64U;
      if (PageShapeChanged || EvictsSinceBloomRefresh_ >= RefreshThresh) {
        RefreshAllBlooms();
      }
    }
    SetPcBloomBit(Dst.Key.EntryPC);
    SetPageBloomForKey(Dst.Key);
    LastImportAudit_.IndexInsertMs +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TII0).count() / 1e6;
  }
  if (NeedAnyBlobPool) {
    for (uint32_t B = 0U; B < BlobCount; ++B) {
      ReleaseGuestBlob(LocalPool[B]);
    }
  }
  if (OutImportedCount) {
    *OutImportedCount = static_cast<size_t>(EntryCount);
  }
  return true;
}

bool ColdProbeFallbackReuseSession::ImportBatchMerge(const uint8_t* Data,
                                                     size_t Size,
                                                     size_t* OutMergedCount,
                                                     uint64_t OverrideSessionId) {
  return ImportBatch(Data, Size, OutMergedCount, OverrideSessionId);
}

bool ColdProbeFallbackReuseSession::ImportBatch(const std::vector<uint8_t>& Blob,
                                                size_t* OutImportedCount,
                                                uint64_t OverrideSessionId) {
  return ImportBatch(Blob.data(), Blob.size(), OutImportedCount, OverrideSessionId);
}

bool ColdProbeFallbackReuseSession::ImportBatch(const uint8_t* Data,
                                                size_t Size,
                                                size_t* OutImportedCount,
                                                uint64_t OverrideSessionId) {
  if (OutImportedCount) {
    *OutImportedCount = 0U;
  }
  if (MaxEntries_ == 0U || MaxTotalBytes_ == 0U || Data == nullptr ||
      Size < sizeof(PortableBatchHeader)) {
    return false;
  }
  PortableBatchHeader BH {};
  std::memcpy(&BH, Data, sizeof(BH));
  const bool UseParallelHash4 = (BH.Flags & kPortableFlagParallelHash4) != 0U;
  const uint32_t BaseFlags = BH.Flags & ~kPortableFlagParallelHash4;
  if (BH.Magic != kPortableBatchMagic || BH.Version != kPortableBatchVersion ||
      (BaseFlags != 0U && BaseFlags != kPortableFlagZeroSkip &&
       BaseFlags != kPortableFlagLZ && BaseFlags != kPortableFlagBlobPool &&
       BaseFlags != kPortableFlagBlobPoolLZ) ||
      BH.EntryCount > kMaxPortableBatchEntries ||
      BH.TotalBytes != static_cast<uint64_t>(Size - sizeof(PortableBatchHeader))) {
    return false;
  }
  // Note (Z3 W497): keep eager HashParallel4Bytes64 + vectorized ERMS memcpy on
  // RawFast import (W495 deferred CopyAndUpdate regressed p1_copy_ms 2.16->9.42 ms
  // under cold-DRAM load, tipping n2_saved_pct=-1.2%). W494 export fusion stays ON.
  auto TIChk0 = std::chrono::steady_clock::now();
  const uint64_t ActualChecksum = UseParallelHash4
      ? HashParallel4Bytes64(Data + sizeof(PortableBatchHeader), static_cast<size_t>(BH.TotalBytes))
      : ColdFrontendReuseCache::HashGuestBytes64(
            Data + sizeof(PortableBatchHeader), static_cast<size_t>(BH.TotalBytes));
  LastImportChecksumMs_ =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - TIChk0).count() / 1e6;
  if (ActualChecksum != BH.Checksum64) {
    return false;
  }
  if (BaseFlags == kPortableFlagBlobPool) {
    return ImportBatchBlobPool(
        BH.EntryCount, Data + sizeof(PortableBatchHeader), static_cast<size_t>(BH.TotalBytes),
        OutImportedCount, OverrideSessionId);
  }
  if (BaseFlags == kPortableFlagBlobPoolLZ) {
    return ImportBatchBlobPoolLZ(
        BH.EntryCount, Data + sizeof(PortableBatchHeader), static_cast<size_t>(BH.TotalBytes),
        OutImportedCount, OverrideSessionId);
  }

  // Optional lossless decompression (ZeroSkip v1 or LZ77 v1) with strict
  // bomb/truncation/trailing guards; uninitialized scratch avoids 10MB zero-fill (Z3 W453).
  std::unique_ptr<uint8_t[]> DecompBuf;
  const uint8_t* PayloadData = Data + sizeof(PortableBatchHeader);
  size_t PayloadSize = static_cast<size_t>(BH.TotalBytes);
  if (BaseFlags == kPortableFlagZeroSkip || BaseFlags == kPortableFlagLZ) {
    if (PayloadSize < sizeof(uint64_t)) {
      return false;
    }
    uint64_t RawLen64 = 0ULL;
    std::memcpy(&RawLen64, PayloadData, sizeof(RawLen64));
    const size_t EntryHdrOverhead = static_cast<size_t>(BH.EntryCount) * sizeof(PortableEntryHeader);
    if (BH.EntryCount == 0U) {
      if (RawLen64 != 0ULL || PayloadSize != sizeof(uint64_t)) {
        return false;
      }
    } else if (RawLen64 == 0ULL ||
               EntryHdrOverhead > std::numeric_limits<size_t>::max() - MaxTotalBytes_ ||
               RawLen64 > static_cast<uint64_t>(MaxTotalBytes_ + EntryHdrOverhead)) {
      return false; // Decompression bomb guard BEFORE allocating!
    }
    const size_t RawLen = static_cast<size_t>(RawLen64);
    if (RawLen > 0U) {
      DecompBuf.reset(new uint8_t[RawLen]);
    }
    if (BaseFlags == kPortableFlagLZ) {
      if (!DecompressLZ77Raw(PayloadData, PayloadSize, RawLen, DecompBuf.get())) {
        return false;
      }
    } else {
      size_t InPos = sizeof(uint64_t);
      size_t OutPos = 0U;
      while (OutPos < RawLen) {
        if (InPos >= PayloadSize) {
          return false; // Truncated mask byte.
        }
        const uint8_t Mask = PayloadData[InPos++];
        const size_t Group = (RawLen - OutPos < 8U) ? (RawLen - OutPos) : 8U;
        if (Group < 8U && (Mask >> Group) != 0U) {
          return false; // Non-canonical trailing bits.
        }
        size_t Need = 0U;
        for (size_t B = 0U; B < Group; ++B) {
          Need += static_cast<size_t>((Mask >> B) & 1U);
        }
        if (Need > PayloadSize - InPos) {
          return false; // Truncated data bytes.
        }
        for (size_t B = 0U; B < Group; ++B) {
          DecompBuf[OutPos + B] = ((Mask >> B) & 1U) ? PayloadData[InPos++] : 0U;
        }
        OutPos += Group;
      }
      if (InPos != PayloadSize) {
        return false; // Trailing garbage after stream end.
      }
    }
    PayloadData = DecompBuf.get();
    PayloadSize = RawLen;
  }

  // Zero-staging Pass 1: validate ALL entries in-place BEFORE mutating *this
  // (zero temporary std::vector of entry payloads; stack scratch for <= 2 KiB IR).
  const uint8_t* const StreamBase = PayloadData;
  const size_t StreamSize = PayloadSize;
  size_t Off = 0U;
  alignas(16) uint8_t StackData[2048];
  alignas(16) uint8_t StackList[2048];
  CapturedIRListSnapshot::AlignedBuffer HeapData;
  size_t HeapDataCap = 0U;
  CapturedIRListSnapshot::AlignedBuffer HeapList;
  size_t HeapListCap = 0U;

  for (uint32_t I = 0; I < BH.EntryCount; ++I) {
    if (StreamSize - Off < sizeof(PortableEntryHeader)) {
      return false;
    }
    PortableEntryHeader EH {};
    std::memcpy(&EH, StreamBase + Off, sizeof(EH));
    Off += sizeof(EH);

    const bool HasDowngraded = (EH.Flags & kPEFlagDowngraded) != 0U;
    if (EH.EntryMagic != kPortableEntryMagic || EH.Reserved2 != 0U ||
        (!HasDowngraded && EH.Reserved != 0U) ||
        (HasDowngraded && (EH.Reserved == 0U || EH.MaxInstructions >= EH.Reserved ||
                           (EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U)) ||
        (EH.Flags & ~kPEFlagAllValid) != 0U || EH.RegionKind > 2U) {
      return false;
    }
    const auto Kind = static_cast<FrontendRegionKind>(EH.RegionKind);
    const bool HasPage2 = (EH.Flags & kPEFlagHasPage2) != 0U;
    const bool EnableMb = (EH.Flags & kPEFlagEnableMultiblock) != 0U;
    const bool MbClosed = (EH.Flags & kPEFlagMultiblockClosed) != 0U;
    const bool BudgetSafe = (EH.Flags & kPEFlagBudgetContextSafe) != 0U;
    const bool WasPostRA = (EH.Flags & kPEFlagWasPostRA) != 0U;
    const bool HasPartial = (EH.Flags & kPEFlagHasTrailingPartialInsn) != 0U;
    if ((Kind == FrontendRegionKind::MultiBlockJIT && !EnableMb) ||
        (Kind != FrontendRegionKind::MultiBlockJIT && EnableMb)) {
      return false;
    }
    if (EH.RegionCodeSize == 0U || EH.Page1SpanBytes == 0U ||
        EH.Page1SpanBytes > CapturedIRListSnapshot::kMaxDataBytes ||
        EH.Page1SpanOffset > EH.RegionCodeSize ||
        EH.Page1SpanBytes > EH.RegionCodeSize - EH.Page1SpanOffset) {
      return false;
    }
    if (!HasPage2 && (EH.Page2Base != 0ULL || EH.Page2Size != 0U ||
                      EH.Page2SpanOffset != 0U || EH.Page2SpanBytes != 0U)) {
      return false;
    }
    if (HasPage2 && EH.Page2Size == 0U) {
      return false;
    }
    if (HasPage2 && Kind == FrontendRegionKind::MultiBlockJIT && EH.Page2SpanBytes == 0U) {
      return false;
    }
    if (EH.Page2SpanBytes > CapturedIRListSnapshot::kMaxDataBytes ||
        (EH.Page2SpanBytes > 0U &&
         (EH.Page2SpanOffset > EH.Page2Size ||
          EH.Page2SpanBytes > EH.Page2Size - EH.Page2SpanOffset)) ||
        (EH.Page2SpanBytes == 0U && EH.Page2SpanOffset != 0U)) {
      return false;
    }
    if (EH.DataSize == 0U || EH.DataSize > CapturedIRListSnapshot::kMaxDataBytes ||
        EH.ListSize < sizeof(FEXCore::IR::OrderedNode) * 2U ||
        EH.ListSize > CapturedIRListSnapshot::kMaxListBytes ||
        (EH.ListSize % sizeof(FEXCore::IR::OrderedNode)) != 0U) {
      return false;
    }
    const size_t RawBytes = static_cast<size_t>(EH.Page1SpanBytes) +
                            static_cast<size_t>(EH.Page2SpanBytes) +
                            static_cast<size_t>(EH.DataSize) +
                            static_cast<size_t>(EH.ListSize);
    if (RawBytes > StreamSize - Off) {
      return false;
    }
    const size_t NeedDataOff = AlignUp16(static_cast<size_t>(EH.Page1SpanBytes) +
                                         static_cast<size_t>(EH.Page2SpanBytes));
    const size_t NeedDataAligned = AlignUp16(static_cast<size_t>(EH.DataSize));
    if (NeedDataOff > std::numeric_limits<size_t>::max() - NeedDataAligned ||
        NeedDataOff + NeedDataAligned > std::numeric_limits<size_t>::max() - static_cast<size_t>(EH.ListSize)) {
      return false;
    }
    const size_t NeedBytes = NeedDataOff + NeedDataAligned + static_cast<size_t>(EH.ListSize);
    if (NeedBytes > MaxSingleEntryBytes_ || NeedBytes > MaxTotalBytes_) {
      return false;
    }

    const uint8_t* P1Ptr = StreamBase + Off;
    Off += EH.Page1SpanBytes;
    const uint8_t* P2Ptr = (EH.Page2SpanBytes > 0U) ? (StreamBase + Off) : nullptr;
    Off += EH.Page2SpanBytes;
    const uint8_t* DataPtr = StreamBase + Off;
    Off += EH.DataSize;
    const uint8_t* ListPtr = StreamBase + Off;
    Off += EH.ListSize;

    // Verify stored guest byte hashes match payloads verbatim.
    if (EH.BytesHash != ColdFrontendReuseCache::HashGuestBytes64(P1Ptr, EH.Page1SpanBytes)) {
      return false;
    }
    if (EH.Page2SpanBytes > 0U &&
        EH.Page2BytesHash != ColdFrontendReuseCache::HashGuestBytes64(P2Ptr, EH.Page2SpanBytes)) {
      return false;
    }
    if (EH.Page2SpanBytes == 0U && EH.Page2BytesHash != 0ULL) {
      return false;
    }

    // Use stack scratch (0 heap allocs!) for IR <= 2 KiB; heap only for oversized IR.
    uint8_t* AlignD = nullptr;
    if ((reinterpret_cast<uintptr_t>(DataPtr) % alignof(FEXCore::IR::IROp_Header)) == 0U) {
      AlignD = const_cast<uint8_t*>(DataPtr);
    } else if (EH.DataSize <= sizeof(StackData)) {
      std::memcpy(StackData, DataPtr, EH.DataSize);
      AlignD = StackData;
    } else {
      if (!EnsureAlignedCapacity(HeapData, HeapDataCap, EH.DataSize)) {
        return false;
      }
      std::memcpy(HeapData.get(), DataPtr, EH.DataSize);
      AlignD = HeapData.get();
    }
    uint8_t* AlignL = nullptr;
    if ((reinterpret_cast<uintptr_t>(ListPtr) % alignof(FEXCore::IR::OrderedNode)) == 0U) {
      AlignL = const_cast<uint8_t*>(ListPtr);
    } else if (EH.ListSize <= sizeof(StackList)) {
      std::memcpy(StackList, ListPtr, EH.ListSize);
      AlignL = StackList;
    } else {
      if (!EnsureAlignedCapacity(HeapList, HeapListCap, EH.ListSize)) {
        return false;
      }
      std::memcpy(HeapList.get(), ListPtr, EH.ListSize);
      AlignL = HeapList.get();
    }
    if (!ValidateBufferGeometry(reinterpret_cast<uintptr_t>(AlignD), EH.DataSize,
                                reinterpret_cast<uintptr_t>(AlignL), EH.ListSize)) {
      return false;
    }
    FEXCore::IR::IRListView View(AlignD, AlignL, EH.DataSize, EH.ListSize);
    if (View.GetHeader() == nullptr || View.PostRA() != WasPostRA) {
      return false;
    }
    if (EH.ProducerMaxInstructions != 0U &&
        (EH.ProducerMaxInstructions != 32U ||
         Kind != FrontendRegionKind::SingleBlockColdProbe ||
         EnableMb || EH.MaxInstructions != 32U ||
         !BudgetSafe || !MbClosed || !WasPostRA || HasPartial ||
         EH.DecodedInstructions == 0U || EH.DecodedInstructions >= 32U ||
         !CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
              View, EH.BasePC, EH.RegionCodeSize, HasPage2)
              .TerminalExitForBudgetProof)) {
      return false;
    }
  }
  if (Off != StreamSize) {
    return false;
  }

  // Pass 2: re-walk validated blob in-place and commit LRU -> MRU (zero staging vector).
  Off = 0U;
  for (uint32_t I = 0; I < BH.EntryCount; ++I) {
    PortableEntryHeader EH {};
    std::memcpy(&EH, StreamBase + Off, sizeof(EH));
    Off += sizeof(EH);
    const uint8_t* P1Ptr = StreamBase + Off;
    Off += EH.Page1SpanBytes;
    const uint8_t* P2Ptr = (EH.Page2SpanBytes > 0U) ? (StreamBase + Off) : nullptr;
    Off += EH.Page2SpanBytes;
    const uint8_t* DataPtr = StreamBase + Off;
    Off += EH.DataSize;
    const uint8_t* ListPtr = StreamBase + Off;
    Off += EH.ListSize;
    size_t NeedBytes =
        AlignUp16(static_cast<size_t>(EH.Page1SpanBytes) + static_cast<size_t>(EH.Page2SpanBytes)) +
        AlignUp16(static_cast<size_t>(EH.DataSize)) + static_cast<size_t>(EH.ListSize);
    size_t PreCompLen = 0U;
    bool UseLZSlot = false;
    if (EnableInMemoryLZ_ &&
        CompressRawIRIntoScratch(DataPtr, EH.DataSize, ListPtr, EH.ListSize, PreCompLen)) {
      if (PreCompLen < NeedBytes) {
        NeedBytes = PreCompLen;
        UseLZSlot = true;
      }
    }
    const ValidatedPortableEntry PE{EH, P1Ptr, P2Ptr, DataPtr, ListPtr, NeedBytes};
    const auto Kind = static_cast<FrontendRegionKind>(EH.RegionKind);
    const bool HasPage2 = (EH.Flags & kPEFlagHasPage2) != 0U;
    const bool EnableMb = (EH.Flags & kPEFlagEnableMultiblock) != 0U;
    const uint64_t EffSession = (OverrideSessionId != 0ULL) ? OverrideSessionId : EH.SessionId;
    const bool P1Sliced =
        (EH.Page1SpanOffset > 0U) || (EH.Page1SpanBytes < EH.RegionCodeSize);
    const bool P2Sliced =
        HasPage2 && (EH.Page2SpanBytes > 0U) &&
        ((EH.Page2SpanOffset > 0U) || (EH.Page2SpanBytes < EH.Page2Size));

    uint32_t Target = kInvalidSlotIdx;
    bool ReplacingExisting = false;
    uint64_t OldEntryPC = EH.EntryPC;
    if (ActiveCount_ > 0U && !PcIndex_.empty() && MayContainEntryPC(EH.EntryPC)) {
      const size_t Mask = PcIndex_.size() - 1U;
      for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(EH.EntryPC)) & Mask;
           PcIndex_[Pos] != kInvalidSlotIdx;
           Pos = (Pos + 1U) & Mask) {
        const uint32_t Idx = PcIndex_[Pos];
        const auto& K = Slots_[Idx].Data.Key;
        if (K.EntryPC == EH.EntryPC && K.BasePC == EH.BasePC &&
            K.SessionId == EffSession && K.GuestArch == EH.GuestArch &&
            K.AddressMode == EH.AddressMode && K.DispatchMode == EH.DispatchMode &&
            K.RegionKind == Kind && K.MaxInstructions == EH.MaxInstructions &&
            K.SnapshotLimitDowngradedFrom == ((EH.Flags & kPEFlagDowngraded) != 0U ? EH.Reserved : 0U) &&
            K.BudgetContextSafe == ((EH.Flags & kPEFlagBudgetContextSafe) != 0U) &&
            K.BudgetMemoryPages == EH.BudgetMemoryPages &&
            K.Compat32 == ((EH.Flags & kPEFlagCompat32) != 0U) &&
            K.EnableMultiblock == EnableMb &&
            K.MultiblockClosed == ((EH.Flags & kPEFlagMultiblockClosed) != 0U) &&
            K.EnableTailChaining == ((EH.Flags & kPEFlagEnableTailChaining) != 0U) &&
            K.HoistFastMemHelpers == ((EH.Flags & kPEFlagHoistFastMemHelpers) != 0U) &&
            K.ElideStraightlineBudgetCheck == ((EH.Flags & kPEFlagElideStraightlineBudgetCheck) != 0U) &&
            K.InlineExternalTLB == ((EH.Flags & kPEFlagInlineExternalTLB) != 0U) &&
            K.ReadOnlyMemory == ((EH.Flags & kPEFlagReadOnlyMemory) != 0U) &&
            K.TrapFlagOrSingleStep == ((EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U) &&
            K.HasPage2 == HasPage2 && K.Page2Base == EH.Page2Base &&
            K.Page2Size == EH.Page2Size && K.CodePageEpoch == EH.CodePageEpoch &&
            K.PageAuthFlags == EH.PageAuthFlags) {
          Target = Idx;
          OldEntryPC = K.EntryPC;
          ReplacingExisting = true;
          break;
        }
      }
    }
    bool Evicted = false;
    size_t OldTargetBytes = 0U;
    if (Target == kInvalidSlotIdx) {
      if (ActiveCount_ >= MaxEntries_ ||
          (ActiveCount_ > 0U && PE.NeedBytes > MaxTotalBytes_ - TotalStorageBytes_)) {
        Target = SelectEvictionVictim();
        const bool ByteEvict = (ActiveCount_ < MaxEntries_);
        OldEntryPC = Slots_[Target].Data.Key.EntryPC;
        OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
        TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
            ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
        Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
        Slots_[Target].ReuseToken = 0U;
        IndexErase(Target, OldEntryPC);
        ++CacheStats_.Evictions;
        ++EvictsSinceBloomRefresh_;
        if (ByteEvict) {
          ++CacheStats_.ByteBudgetEvictions;
        }
        Evicted = true;
        MoveToFront(Target);
        while (ActiveCount_ > 1U && PE.NeedBytes > MaxTotalBytes_ - TotalStorageBytes_) {
          const uint32_t ExtraIdx = SelectEvictionVictim(Target);
          if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) {
            break;
          }
          IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
          ClearAndRecycleNoRebuild(ExtraIdx);
          ++CacheStats_.Evictions;
          ++EvictsSinceBloomRefresh_;
          ++CacheStats_.ByteBudgetEvictions;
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
    } else {
      OldTargetBytes = Slots_[Target].Data.Snapshot.CompactUsedBytes;
      TotalStorageBytes_ = (TotalStorageBytes_ >= OldTargetBytes)
          ? (TotalStorageBytes_ - OldTargetBytes) : 0U;
      Slots_[Target].Data.Snapshot.CompactUsedBytes = 0U;
      Slots_[Target].ReuseToken = 0U;
      MoveToFront(Target);
      while (ActiveCount_ > 1U && PE.NeedBytes > MaxTotalBytes_ - TotalStorageBytes_) {
        const uint32_t ExtraIdx = SelectEvictionVictim(Target);
        if (ExtraIdx == kInvalidSlotIdx || ExtraIdx == Target) {
          break;
        }
        IndexErase(ExtraIdx, Slots_[ExtraIdx].Data.Key.EntryPC);
        ClearAndRecycleNoRebuild(ExtraIdx);
        ++CacheStats_.Evictions;
        ++EvictsSinceBloomRefresh_;
        ++CacheStats_.ByteBudgetEvictions;
        Evicted = true;
      }
    }

    auto& Dst = Slots_[Target].Data;
    const size_t TotalGuest = static_cast<size_t>(EH.Page1SpanBytes) +
                              static_cast<size_t>(EH.Page2SpanBytes);
    const size_t DataOff = AlignUp16(TotalGuest);
    const size_t ListOff = DataOff + AlignUp16(static_cast<size_t>(EH.DataSize));
    if (!EnsureAlignedCapacity(Dst.Snapshot.CompactStorage, Dst.Snapshot.CompactCapacity, PE.NeedBytes)) {
      ClearAndRecycle(Target, OldEntryPC);
      return false;
    }
    EvictHotForSlot(Target);
    ReleaseGuestBlob(Slots_[Target].P1PoolIdx);
    ReleaseGuestBlob(Slots_[Target].P2PoolIdx);
    ReleaseImportSlab(Slots_[Target].SlabIdx);
    Dst.Snapshot.SlabBase = nullptr;
    uint8_t* Base = Dst.Snapshot.CompactStorage.get();
    if (UseLZSlot) {
      Slots_[Target].P1PoolIdx = AcquireGuestBlob(PE.P1Ptr, EH.Page1SpanBytes, EH.BytesHash);
      Slots_[Target].P2PoolIdx = (EH.Page2SpanBytes > 0U)
          ? AcquireGuestBlob(PE.P2Ptr, EH.Page2SpanBytes, EH.Page2BytesHash) : kInvalidSlotIdx;
      std::memcpy(Base, InMemLZCompScratch_.get(), PreCompLen);
      Slots_[Target].InMemLZBytes = static_cast<uint32_t>(PreCompLen);
    } else {
      std::memcpy(Base, PE.P1Ptr, EH.Page1SpanBytes);
      if (EH.Page2SpanBytes > 0U) {
        std::memcpy(Base + EH.Page1SpanBytes, PE.P2Ptr, EH.Page2SpanBytes);
      }
      std::memcpy(Base + DataOff, PE.DataPtr, EH.DataSize);
      std::memcpy(Base + ListOff, PE.ListPtr, EH.ListSize);
      Slots_[Target].InMemLZBytes = 0U;
    }

    auto& S = Dst.Snapshot;
    S.Data.reset(); S.DataCapacity = 0;
    S.ListData.reset(); S.ListCapacity = 0;
    S.GuestBytesSize = EH.Page1SpanBytes;
    S.Page2BytesSize = EH.Page2SpanBytes;
    S.CompactUsedBytes = PE.NeedBytes;
    S.DataOffset = UseLZSlot ? 0U : DataOff;
    S.ListOffset = UseLZSlot ? 0U : ListOff;
    S.DataSize = EH.DataSize;
    S.ListSize = EH.ListSize;
    S.WasPostRA = (EH.Flags & kPEFlagWasPostRA) != 0U;
    S.DecodedInstructions = EH.DecodedInstructions;
    S.DecodedBytes = EH.DecodedBytes;
    S.ExactExceptionBoundaryPC = EH.ExactExceptionBoundaryPC;
    S.PageAuthFlags = EH.PageAuthFlags;
    S.HasTrailingPartialInsn = (EH.Flags & kPEFlagHasTrailingPartialInsn) != 0U;
    S.CodePageEpoch = EH.CodePageEpoch;
    S.SessionId = EffSession;
    S.VerifiedSnapshotReads = EH.VerifiedSnapshotReads;
    S.VerifiedMarkerCount = EH.VerifiedMarkerCount;
    S.MultiblockClosed = (EH.Flags & kPEFlagMultiblockClosed) != 0U;
    S.ProducerMaxInstructions = EH.ProducerMaxInstructions;
    S.CallSiteInsns = EH.CallSiteInsns;
    S.CallSiteBytes = EH.CallSiteBytes;
    S.CallSiteTarget = EH.CallSiteTarget;
    S.SnapshotMarkerFlags = EH.SnapshotMarkerFlags;
    TotalStorageBytes_ += PE.NeedBytes;

    const bool PageShapeChanged = ReplacingExisting &&
        (Dst.Key.RegionCodeSize != EH.RegionCodeSize ||
         Dst.Key.HasPage2 != HasPage2 ||
         Dst.Key.Page2Base != EH.Page2Base ||
         Dst.Key.Page2Size != EH.Page2Size);
    Dst.Key.GuestArch = EH.GuestArch;
    Dst.Key.EntryPC = EH.EntryPC;
    Dst.Key.BasePC = EH.BasePC;
    Dst.Key.RegionCodeSize = EH.RegionCodeSize;
    Dst.Key.DecodedBytes = EH.DecodedBytes;
    Dst.Key.HasPage2 = HasPage2;
    Dst.Key.Page2Base = EH.Page2Base;
    Dst.Key.Page2Size = EH.Page2Size;
    Dst.Key.GuestBytes.clear();
    Dst.Key.MaxInstructions = EH.MaxInstructions;
    Dst.Key.SnapshotLimitDowngradedFrom =
        ((EH.Flags & kPEFlagDowngraded) != 0U) ? EH.Reserved : 0U;
    Dst.Key.BudgetContextSafe = (EH.Flags & kPEFlagBudgetContextSafe) != 0U;
    Dst.Key.BudgetMemoryPages = EH.BudgetMemoryPages;
    Dst.Key.Compat32 = (EH.Flags & kPEFlagCompat32) != 0U;
    Dst.Key.EnableMultiblock = EnableMb;
    Dst.Key.MultiblockClosed = S.MultiblockClosed;
    Dst.Key.EnableTailChaining = (EH.Flags & kPEFlagEnableTailChaining) != 0U;
    Dst.Key.HoistFastMemHelpers = (EH.Flags & kPEFlagHoistFastMemHelpers) != 0U;
    Dst.Key.ElideStraightlineBudgetCheck = (EH.Flags & kPEFlagElideStraightlineBudgetCheck) != 0U;
    Dst.Key.InlineExternalTLB = (EH.Flags & kPEFlagInlineExternalTLB) != 0U;
    Dst.Key.ReadOnlyMemory = (EH.Flags & kPEFlagReadOnlyMemory) != 0U;
    Dst.Key.TrapFlagOrSingleStep = (EH.Flags & kPEFlagTrapFlagOrSingleStep) != 0U;
    Dst.Key.AddressMode = EH.AddressMode;
    Dst.Key.DispatchMode = EH.DispatchMode;
    Dst.Key.RegionKind = Kind;
    Dst.Key.CodePageEpoch = EH.CodePageEpoch;
    Dst.Key.PageAuthFlags = EH.PageAuthFlags;
    Dst.Key.SessionId = EffSession;

    if (ReplacingExisting && (Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE)) {
      if (Slots_[Target].PCRebindable) {
        ContentIndexErase(Target, Slots_[Target].ContentHash);
      }
      if (Slots_[Target].EntryByteLen > 0U) {
        const uint8_t OldT = Slots_[Target].PrefixTier;
        if (OldT >= 1U) {
          Prefix4IndexErase(Target, Slots_[Target].Prefix4Hash);
        } else if (ShortRebindableCount_ > 0U) {
          --ShortRebindableCount_;
        }
        if (TierCounts_[OldT] > 0U) {
          --TierCounts_[OldT];
          if (TierCounts_[OldT] == 0U) {
            ActiveLenClasses_ &= static_cast<uint8_t>(~(1U << OldT));
          }
        }
        if (Slots_[Target].Data.Key.HasPage2 && !Slots_[Target].Data.Key.Compat32 && HasPage2Count_ > 0U) {
          --HasPage2Count_;
        }
      }
      Slots_[Target].PCRebindable = false;
      Slots_[Target].PCRebindablePIE = false;
      Slots_[Target].ContentHash = 0ULL;
      Slots_[Target].Prefix4Hash = 0ULL;
      Slots_[Target].Prefix4Bytes = 0U;
      Slots_[Target].EntryByteLen = 0U;
      Slots_[Target].PrefixTier = 0U;
      Slots_[Target].FirstByte = 0U;
    }
    Slots_[Target].Page1SpanSliced = P1Sliced;
    Slots_[Target].Page2SpanSliced = P2Sliced;
    Slots_[Target].Page1SpanOffset = EH.Page1SpanOffset;
    Slots_[Target].Page2SpanOffset = EH.Page2SpanOffset;
    Slots_[Target].BytesHash = EH.BytesHash;
    Slots_[Target].Page2BytesHash = EH.Page2BytesHash;
    Slots_[Target].InsertSeq = NextInsertSeq_++;
    Slots_[Target].RawPrefixHash = 0ULL;
    S.ProvenRebindPolicyMask = CapturedIRListSnapshot::kRebindMaskNone;
    S.ProvenRebindSourcePC = 0ULL;
    if (EnableDiffPCIndex_ && !Dst.Key.Compat32 && !S.HasTrailingPartialInsn && S.CallSiteInsns == 0U) {
      uint8_t Mask = CapturedIRListSnapshot::kRebindMaskNone;
      if (UseLZSlot) {
        uint8_t* AlignD = nullptr;
        if ((reinterpret_cast<uintptr_t>(PE.DataPtr) % alignof(FEXCore::IR::IROp_Header)) == 0U) {
          AlignD = const_cast<uint8_t*>(PE.DataPtr);
        } else if (EH.DataSize <= sizeof(StackData)) {
          std::memcpy(StackData, PE.DataPtr, EH.DataSize);
          AlignD = StackData;
        } else if (EnsureAlignedCapacity(HeapData, HeapDataCap, EH.DataSize)) {
          std::memcpy(HeapData.get(), PE.DataPtr, EH.DataSize);
          AlignD = HeapData.get();
        }
        uint8_t* AlignL = nullptr;
        if ((reinterpret_cast<uintptr_t>(PE.ListPtr) % alignof(FEXCore::IR::OrderedNode)) == 0U) {
          AlignL = const_cast<uint8_t*>(PE.ListPtr);
        } else if (EH.ListSize <= sizeof(StackList)) {
          std::memcpy(StackList, PE.ListPtr, EH.ListSize);
          AlignL = StackList;
        } else if (EnsureAlignedCapacity(HeapList, HeapListCap, EH.ListSize)) {
          std::memcpy(HeapList.get(), PE.ListPtr, EH.ListSize);
          AlignL = HeapList.get();
        }
        if (AlignD && AlignL) {
          FEXCore::IR::IRListView ViewU(AlignD, AlignL, EH.DataSize, EH.ListSize);
          Mask = CapturedIRListSnapshot::ComputeRebindPolicyMaskFromView(
              ViewU, EH.EntryPC, Kind == FrontendRegionKind::MultiBlockJIT, HasPage2,
              EnablePieSyscallRebind_);
          S.ProvenRebindPolicyMask = Mask;
          if (Mask != CapturedIRListSnapshot::kRebindMaskNone) {
            S.ProvenRebindSourcePC = EH.EntryPC;
          }
        }
      } else {
        Mask = S.PrecomputeRebindPolicyMask(
            EH.EntryPC, Kind == FrontendRegionKind::MultiBlockJIT, HasPage2,
            EnablePieSyscallRebind_);
      }
      const bool StrictOk = (Mask & CapturedIRListSnapshot::kRebindMaskStrict) != 0U;
      const bool PieOk = Mask != CapturedIRListSnapshot::kRebindMaskNone;
      if (StrictOk && !HasPage2) {
        Slots_[Target].PCRebindable = true;
        Slots_[Target].ContentHash = ComputeContentKeyHash(
            Dst.Key, EH.BytesHash, EH.Page1SpanBytes);
      }
      if (PieOk) {
        Slots_[Target].PCRebindablePIE = true;
        const uint64_t StoredStart = EH.BasePC + EH.Page1SpanOffset;
        if (EH.EntryPC >= StoredStart && (EH.EntryPC - StoredStart) < EH.Page1SpanBytes) {
          const size_t EntryRel = static_cast<size_t>(EH.EntryPC - StoredStart);
          const size_t Avail = EH.Page1SpanBytes - EntryRel;
          const uint8_t* EPtr = P1Ptr + EntryRel;
          const uint8_t Tier = ComputePrefixTier(Avail);
          Slots_[Target].FirstByte = EPtr[0];
          Slots_[Target].PrefixTier = Tier;
          Slots_[Target].EntryByteLen = static_cast<uint8_t>((Avail >= 16U) ? 16U : Avail);
          if (Tier >= 1U) {
            const uint64_t PHash = HashPrefixBytes64(EPtr, TierPrefixLen(Tier));
            Slots_[Target].RawPrefixHash = PHash;
            Slots_[Target].Prefix4Bytes = PackPrefix4(EPtr, 4U);
            Slots_[Target].Prefix4Hash = ComputeTierPrefixModeHash(Tier, PHash, Dst.Key);
          }
        }
      }
    }

    Dst.MetaView.DecodedInstructions = S.DecodedInstructions;
    Dst.MetaView.DecodedBytes = S.DecodedBytes;
    Dst.MetaView.ExactExceptionBoundaryPC = S.ExactExceptionBoundaryPC;
    Dst.MetaView.PageAuthFlags = S.PageAuthFlags;
    Dst.MetaView.HasTrailingPartialInsn = S.HasTrailingPartialInsn;
    Dst.MetaView.WasPostRA = S.WasPostRA;
    Dst.MetaView.MultiblockClosed = S.MultiblockClosed;
    Dst.MetaView.ProducerMaxInstructions = S.ProducerMaxInstructions;
    Dst.MetaView.Payload.clear();

    if (!ReplacingExisting) {
      IndexInsert(Target);
    } else {
      if (Slots_[Target].PCRebindable) {
        ContentIndexInsert(Target);
      }
      if ((Slots_[Target].PCRebindable || Slots_[Target].PCRebindablePIE) &&
          Slots_[Target].EntryByteLen > 0U) {
        const uint8_t Tier = Slots_[Target].PrefixTier;
        if (Tier >= 1U) {
          Prefix4IndexInsert(Target);
          Bloom16KSet(Prefix4Bloom_, Slots_[Target].Prefix4Hash);
          if (Tier == 3U) {
            Bloom16KSet(RawPrefix16Bloom_, Slots_[Target].RawPrefixHash);
          } else {
            const uint32_t RBit = RawTierBloomBitFromHash(Slots_[Target].RawPrefixHash);
            if (Tier == 2U) { RawPrefix8Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
            else { RawPrefix4Bloom_[RBit >> 6] |= (1ULL << (RBit & 63U)); }
          }
        } else {
          const uint8_t B = Slots_[Target].FirstByte;
          ShortFirstByteMask_[B >> 6] |= (1ULL << (B & 63U));
          ++ShortRebindableCount_;
        }
        ++TierCounts_[Tier];
        ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
        if (Slots_[Target].Data.Key.HasPage2 && !Slots_[Target].Data.Key.Compat32) {
          ++HasPage2Count_;
          Page2ActiveLenClasses_ |= static_cast<uint8_t>(1U << Tier);
          if (Tier >= 1U) {
            const uint32_t P2B = Page2Prefix4Bit(Slots_[Target].Prefix4Bytes);
            Page2Prefix4Bloom_[P2B >> 6] |= (1ULL << (P2B & 63U));
          }
        }
      }
    }
    if (Evicted) {
      SetPcBloomBit(EH.EntryPC);
      SetPageBloomForKey(Dst.Key);
      if (PageShapeChanged) {
        RebuildFilters();
      }
      const size_t RefreshThresh = std::max<size_t>(MaxEntries_ / 2U, 64U);
      if (EvictsSinceBloomRefresh_ >= RefreshThresh) {
        RefreshAllBlooms();
      }
    } else if (PageShapeChanged) {
      RebuildFilters();
    } else if (!ReplacingExisting) {
      SetPcBloomBit(EH.EntryPC);
      SetPageBloomForKey(Dst.Key);
    }
    ++SessionStats_.ProducerStores;
    ++SessionStats_.ExactRepeatableStores;
  }
  if (OutImportedCount) {
    *OutImportedCount = BH.EntryCount;
  }
  return true;
}

// ============================================================================
// ColdCIRPayloadCache (CCIR v1) — standalone same-PC opaque CIR3/CIR4 cache
// ============================================================================

namespace {
struct CCIRBatchHeader {
  uint32_t Magic {0};
  uint32_t Version {0};
  uint32_t EntryCount {0};
  uint32_t Flags {0};
  uint64_t TotalBytes {0};
  uint64_t Checksum64 {0};
};
static_assert(sizeof(CCIRBatchHeader) == 32U);

constexpr uint32_t kCCIRFlagHasPage2 = 1U << 0;
constexpr uint32_t kCCIRFlagReadOnly = 1U << 1;
constexpr uint32_t kCCIRFlagAllValid = kCCIRFlagHasPage2 | kCCIRFlagReadOnly;

struct CCIREntryHeader {
  uint32_t EntryMagic {0};
  uint32_t Flags {0};
  uint64_t EntryPC {0};
  uint64_t BasePC {0};
  uint32_t RegionCodeSize {0};
  uint32_t Page1Offset {0};
  uint32_t Page1SpanBytes {0};
  uint32_t Page2Size {0};
  uint64_t Page2Base {0};
  uint32_t Page2Offset {0};
  uint32_t Page2SpanBytes {0};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};
  uint32_t ModeFlags {0};
  uint32_t PayloadSize {0};
  uint32_t MarkerFlags {0};
  uint32_t GuestInstCount {0};
  uint32_t DecodedSpanBytes {0};
  uint32_t Reserved {0};
  uint64_t P1Hash {0};
  uint64_t P2Hash {0};
  uint64_t PayloadHash {0};
};
static_assert(sizeof(CCIREntryHeader) == 120U);

bool IsCCIRKeyWellFormed(const ColdCIRPayloadKeyView& K) noexcept {
  if (K.RegionCodeSize == 0U || K.GuestBytesSize != static_cast<size_t>(K.RegionCodeSize) ||
      K.GuestBytesPtr == nullptr) {
    return false;
  }
  if (K.Page1SpanBytes == 0U && K.Page1Offset != 0U) {
    return false;
  }
  if (K.Page1SpanBytes > 0U &&
      (static_cast<size_t>(K.Page1Offset) > K.GuestBytesSize ||
       static_cast<size_t>(K.Page1SpanBytes) > K.GuestBytesSize - static_cast<size_t>(K.Page1Offset))) {
    return false;
  }
  if (!K.HasPage2 && (K.Page2Base != 0ULL || K.Page2Size != 0U || K.Page2BytesSize != 0U ||
                      K.Page2Offset != 0U || K.Page2SpanBytes != 0U)) {
    return false;
  }
  if (K.HasPage2 && (K.Page2Size == 0U || K.Page2BytesPtr == nullptr ||
                     K.Page2BytesSize != static_cast<size_t>(K.Page2Size))) {
    return false;
  }
  if (K.Page2SpanBytes == 0U && K.Page2Offset != 0U) {
    return false;
  }
  if (K.Page2SpanBytes > 0U &&
      (!K.HasPage2 || static_cast<size_t>(K.Page2Offset) > K.Page2BytesSize ||
       static_cast<size_t>(K.Page2SpanBytes) > K.Page2BytesSize - static_cast<size_t>(K.Page2Offset))) {
    return false;
  }
  return true;
}
} // namespace

ColdCIRPayloadCache::ColdCIRPayloadCache(size_t MaxEntries, size_t MaxTotalBytes) noexcept
    : MaxEntries_(MaxEntries), MaxTotalBytes_(MaxTotalBytes) {}

void ColdCIRPayloadCache::SetPcBloomBit(uint64_t EntryPC) noexcept {
  const uint32_t B1 = ColdFrontendReuseCache::GuestPCBloomBit(EntryPC);
  const uint32_t B2 = ColdFrontendReuseCache::GuestPCBloomBit2(EntryPC);
  PcBloom_[B1 >> 6] |= (1ULL << (B1 & 63U));
  PcBloom_[B2 >> 6] |= (1ULL << (B2 & 63U));
}

void ColdCIRPayloadCache::SetPageBloomForRange(uint64_t Base, uint64_t Size) noexcept {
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
    const uint32_t Bit = ColdFrontendReuseCache::PageBloomBit(Pg << 12);
    PageBloom_[Bit >> 6] |= (1ULL << (Bit & 63U));
  }
}

void ColdCIRPayloadCache::SetPageBloomForSlot(const SlotNode& N) noexcept {
  SetPageBloomForRange(N.EntryPC, 1ULL);
  SetPageBloomForRange(N.BasePC, N.RegionCodeSize);
  if (N.HasPage2) {
    SetPageBloomForRange(N.Page2Base, N.Page2Size);
  }
}

bool ColdCIRPayloadCache::PageMayHit(uint64_t PageBase) const noexcept {
  if (ActiveCount_ == 0U) {
    return false;
  }
  if (PageBloomSaturated_) {
    return true;
  }
  const uint32_t Bit = ColdFrontendReuseCache::PageBloomBit(PageBase);
  return ((PageBloom_[Bit >> 6] >> (Bit & 63U)) & 1ULL) != 0ULL;
}

void ColdCIRPayloadCache::RebuildFilters() noexcept {
  for (auto& W : PcBloom_) W = 0ULL;
  for (auto& W : PageBloom_) W = 0ULL;
  PageBloomSaturated_ = false;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    SetPcBloomBit(Slots_[Idx].EntryPC);
    SetPageBloomForSlot(Slots_[Idx]);
  }
}

void ColdCIRPayloadCache::IndexInsert(uint32_t SlotIdx) noexcept {
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[SlotIdx].EntryPC)) & Mask;
  while (PcIndex_[Pos] != kInvalidSlotIdx) {
    Pos = (Pos + 1U) & Mask;
  }
  PcIndex_[Pos] = SlotIdx;
}

void ColdCIRPayloadCache::IndexErase(uint32_t SlotIdx, uint64_t OldEntryPC) noexcept {
  if (PcIndex_.empty()) {
    return;
  }
  const size_t Mask = PcIndex_.size() - 1U;
  size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(OldEntryPC)) & Mask;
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
  size_t Empty = Pos;
  size_t Cur = (Empty + 1U) & Mask;
  while (PcIndex_[Cur] != kInvalidSlotIdx) {
    const uint32_t Cand = PcIndex_[Cur];
    const size_t Home = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Slots_[Cand].EntryPC)) & Mask;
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

void ColdCIRPayloadCache::RebuildIndex() noexcept {
  if (PcIndex_.empty()) {
    return;
  }
  for (auto& V : PcIndex_) V = kInvalidSlotIdx;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdCIRPayloadCache::EnsureIndexCapacity() {
  if (PcIndex_.empty()) {
    PcIndex_.assign(16U, kInvalidSlotIdx);
    return;
  }
  if ((ActiveCount_ + 1U) * 2U <= PcIndex_.size()) {
    return;
  }
  PcIndex_.assign(PcIndex_.size() * 2U, kInvalidSlotIdx);
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Next) {
    IndexInsert(Idx);
  }
}

void ColdCIRPayloadCache::UnlinkActive(uint32_t Idx) noexcept {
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

void ColdCIRPayloadCache::PushFrontActive(uint32_t Idx) noexcept {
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

void ColdCIRPayloadCache::MoveToFront(uint32_t Idx) noexcept {
  if (Idx == Head_) {
    return;
  }
  UnlinkActive(Idx);
  PushFrontActive(Idx);
}

uint32_t ColdCIRPayloadCache::SelectEvictionVictim(uint32_t ExcludeIdx) noexcept {
  uint32_t Cand = (Tail_ == ExcludeIdx && Tail_ != kInvalidSlotIdx) ? Slots_[Tail_].Prev : Tail_;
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
      Cand = (NextCand == ExcludeIdx && NextCand != kInvalidSlotIdx) ? Slots_[NextCand].Prev : NextCand;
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

void ColdCIRPayloadCache::ClearAndRecycleNoRebuild(uint32_t Idx) noexcept {
  auto& N = Slots_[Idx];
  if (!N.Active) {
    return;
  }
  UnlinkActive(Idx);
  const size_t Used = N.Storage.size();
  TotalStorageBytes_ = (TotalStorageBytes_ >= Used) ? (TotalStorageBytes_ - Used) : 0U;
  N.Storage.clear();
  N.Active = false;
  N.ReuseToken = 0U;
  N.InsertSeq = 0ULL;
  N.PayloadSize = 0U;
  N.MarkerFlags = 0U;
  N.GuestInstCount = 0U;
  N.DecodedSpanBytes = 0U;
  --ActiveCount_;
  N.Next = FreeHead_;
  FreeHead_ = Idx;
}

bool ColdCIRPayloadCache::Store(const ColdCIRPayloadKeyView& Key,
                                const uint8_t* PayloadPtr,
                                size_t PayloadSize,
                                uint32_t MarkerFlags,
                                uint32_t GuestInstCount,
                                uint32_t DecodedSpanBytes) {
  if (MaxEntries_ == 0U || MaxTotalBytes_ == 0U || PayloadPtr == nullptr || PayloadSize == 0U ||
      !IsCCIRKeyWellFormed(Key)) {
    return false;
  }
  const size_t P1Off = (Key.Page1SpanBytes > 0U) ? static_cast<size_t>(Key.Page1Offset) : 0U;
  const size_t P1Len = (Key.Page1SpanBytes > 0U) ? static_cast<size_t>(Key.Page1SpanBytes) : Key.GuestBytesSize;
  const size_t P2Off = (Key.HasPage2 && Key.Page2SpanBytes > 0U) ? static_cast<size_t>(Key.Page2Offset) : 0U;
  const size_t P2Len = (Key.HasPage2 && Key.Page2SpanBytes > 0U) ? static_cast<size_t>(Key.Page2SpanBytes) : Key.Page2BytesSize;
  if (P1Len > std::numeric_limits<size_t>::max() - P2Len ||
      P1Len + P2Len > std::numeric_limits<size_t>::max() - PayloadSize) {
    return false;
  }
  const size_t Need = P1Len + P2Len + PayloadSize;
  if (Need > MaxSingleEntryBytes_ || Need > MaxTotalBytes_) {
    return false;
  }
  uint32_t Target = kInvalidSlotIdx;
  bool Replacing = false;
  if (!PcIndex_.empty() && MayContainEntryPC(Key.EntryPC)) {
    const size_t Mask = PcIndex_.size() - 1U;
    for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Key.EntryPC)) & Mask;
         PcIndex_[Pos] != kInvalidSlotIdx;
         Pos = (Pos + 1U) & Mask) {
      const uint32_t Idx = PcIndex_[Pos];
      const auto& N = Slots_[Idx];
      if (N.EntryPC == Key.EntryPC && N.BasePC == Key.BasePC &&
          N.SessionId == Key.SessionId && N.CodePageEpoch == Key.CodePageEpoch &&
          N.ReadOnlyMemory == Key.ReadOnlyMemory && N.ModeFlags == Key.ModeFlags &&
          N.HasPage2 == Key.HasPage2 && N.Page2Base == Key.Page2Base && N.Page2Size == Key.Page2Size) {
        Target = Idx;
        Replacing = true;
        break;
      }
    }
  }
  bool Evicted = false;
  if (Target == kInvalidSlotIdx) {
    if (ActiveCount_ >= MaxEntries_ || (ActiveCount_ > 0U && Need > MaxTotalBytes_ - TotalStorageBytes_)) {
      Target = SelectEvictionVictim();
      const size_t OldUsed = Slots_[Target].Storage.size();
      TotalStorageBytes_ = (TotalStorageBytes_ >= OldUsed) ? (TotalStorageBytes_ - OldUsed) : 0U;
      Slots_[Target].Storage.clear();
      Slots_[Target].ReuseToken = 0U;
      IndexErase(Target, Slots_[Target].EntryPC);
      ++Stats_.Evictions;
      Evicted = true;
      MoveToFront(Target);
      while (ActiveCount_ > 1U && Need > MaxTotalBytes_ - TotalStorageBytes_) {
        const uint32_t Extra = SelectEvictionVictim(Target);
        if (Extra == kInvalidSlotIdx || Extra == Target) break;
        IndexErase(Extra, Slots_[Extra].EntryPC);
        ClearAndRecycleNoRebuild(Extra);
        ++Stats_.Evictions;
      }
    } else {
      EnsureIndexCapacity();
      if (FreeHead_ != kInvalidSlotIdx) {
        Target = FreeHead_;
        FreeHead_ = Slots_[Target].Next;
      } else {
        if (Slots_.size() >= kInvalidSlotIdx) return false;
        Target = static_cast<uint32_t>(Slots_.size());
        Slots_.emplace_back();
      }
      Slots_[Target].Active = true;
      Slots_[Target].ReuseToken = 0U;
      ++ActiveCount_;
      PushFrontActive(Target);
    }
  } else {
    const size_t OldUsed = Slots_[Target].Storage.size();
    TotalStorageBytes_ = (TotalStorageBytes_ >= OldUsed) ? (TotalStorageBytes_ - OldUsed) : 0U;
    Slots_[Target].Storage.clear();
    Slots_[Target].ReuseToken = 0U;
    MoveToFront(Target);
    while (ActiveCount_ > 1U && Need > MaxTotalBytes_ - TotalStorageBytes_) {
      const uint32_t Extra = SelectEvictionVictim(Target);
      if (Extra == kInvalidSlotIdx || Extra == Target) break;
      IndexErase(Extra, Slots_[Extra].EntryPC);
      ClearAndRecycleNoRebuild(Extra);
      ++Stats_.Evictions;
      Evicted = true;
    }
  }

  auto& Dst = Slots_[Target];
  Dst.Storage.resize(Need);
  std::memcpy(Dst.Storage.data(), Key.GuestBytesPtr + P1Off, P1Len);
  if (P2Len > 0U) {
    std::memcpy(Dst.Storage.data() + P1Len, Key.Page2BytesPtr + P2Off, P2Len);
  }
  std::memcpy(Dst.Storage.data() + P1Len + P2Len, PayloadPtr, PayloadSize);
  TotalStorageBytes_ += Need;

  Dst.HasPage2 = Key.HasPage2;
  Dst.ReadOnlyMemory = Key.ReadOnlyMemory;
  Dst.EntryPC = Key.EntryPC;
  Dst.BasePC = Key.BasePC;
  Dst.RegionCodeSize = Key.RegionCodeSize;
  Dst.Page1Offset = static_cast<uint32_t>(P1Off);
  Dst.Page1SpanBytes = static_cast<uint32_t>(P1Len);
  Dst.Page2Base = Key.Page2Base;
  Dst.Page2Size = Key.Page2Size;
  Dst.Page2Offset = static_cast<uint32_t>(P2Off);
  Dst.Page2SpanBytes = static_cast<uint32_t>(P2Len);
  Dst.CodePageEpoch = Key.CodePageEpoch;
  Dst.ModeFlags = Key.ModeFlags;
  Dst.SessionId = Key.SessionId;
  Dst.PayloadSize = static_cast<uint32_t>(PayloadSize);
  Dst.MarkerFlags = MarkerFlags;
  Dst.GuestInstCount = GuestInstCount;
  Dst.DecodedSpanBytes = (DecodedSpanBytes != 0U)
                             ? DecodedSpanBytes
                             : static_cast<uint32_t>(P1Len + P2Len);
  Dst.P1Hash = ColdFrontendReuseCache::HashGuestBytes64(Key.GuestBytesPtr + P1Off, P1Len);
  Dst.P2Hash = (P2Len > 0U) ? ColdFrontendReuseCache::HashGuestBytes64(Key.Page2BytesPtr + P2Off, P2Len) : 0ULL;
  Dst.PayloadHash = ColdFrontendReuseCache::HashGuestBytes64(PayloadPtr, PayloadSize);
  Dst.InsertSeq = NextInsertSeq_++;

  if (!Replacing) {
    IndexInsert(Target);
  }
  if (Evicted) {
    RebuildFilters();
  } else if (!Replacing) {
    SetPcBloomBit(Dst.EntryPC);
    SetPageBloomForSlot(Dst);
  }
  ++Stats_.Stores;
  return true;
}

bool ColdCIRPayloadCache::Lookup(const ColdCIRPayloadKeyView& Key,
                                 const uint8_t*& OutPayloadPtr,
                                 size_t& OutPayloadSize,
                                 ColdCIRPayloadMeta* OutMeta) noexcept {
  if (!MayContainEntryPC(Key.EntryPC) || PcIndex_.empty() || !IsCCIRKeyWellFormed(Key)) {
    ++Stats_.Misses;
    return false;
  }
  const size_t Mask = PcIndex_.size() - 1U;
  for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(Key.EntryPC)) & Mask;
       PcIndex_[Pos] != kInvalidSlotIdx;
       Pos = (Pos + 1U) & Mask) {
    const uint32_t Idx = PcIndex_[Pos];
    auto& N = Slots_[Idx];
    if (N.EntryPC != Key.EntryPC || N.SessionId != Key.SessionId ||
        N.CodePageEpoch != Key.CodePageEpoch || N.ReadOnlyMemory != Key.ReadOnlyMemory ||
        N.ModeFlags != Key.ModeFlags || N.HasPage2 != Key.HasPage2) {
      continue;
    }
    if (N.Page1Offset > std::numeric_limits<uint64_t>::max() - N.BasePC) {
      continue;
    }
    const uint64_t P1Start = N.BasePC + N.Page1Offset;
    if ((Key.BasePC & ~4095ULL) != (P1Start & ~4095ULL) || Key.BasePC > P1Start) {
      continue;
    }
    const uint64_t Rel1 = P1Start - Key.BasePC;
    if (Rel1 > Key.GuestBytesSize || N.Page1SpanBytes > Key.GuestBytesSize - Rel1) {
      continue;
    }
    if (std::memcmp(N.Storage.data(), Key.GuestBytesPtr + Rel1, N.Page1SpanBytes) != 0) {
      continue;
    }
    if (N.HasPage2) {
      if (N.Page2Offset > std::numeric_limits<uint64_t>::max() - N.Page2Base) {
        continue;
      }
      const uint64_t P2Start = N.Page2Base + N.Page2Offset;
      if ((Key.Page2Base & ~4095ULL) != (P2Start & ~4095ULL) || Key.Page2Base > P2Start) {
        continue;
      }
      const uint64_t Rel2 = P2Start - Key.Page2Base;
      if (Rel2 > Key.Page2BytesSize || N.Page2SpanBytes > Key.Page2BytesSize - Rel2) {
        continue;
      }
      if (std::memcmp(N.Storage.data() + N.Page1SpanBytes, Key.Page2BytesPtr + Rel2, N.Page2SpanBytes) != 0) {
        continue;
      }
    }
    if (N.ReuseToken < kMaxReuseToken) {
      ++N.ReuseToken;
    }
    MoveToFront(Idx);
    OutPayloadPtr = N.Storage.data() + N.Page1SpanBytes + N.Page2SpanBytes;
    OutPayloadSize = N.PayloadSize;
    if (OutMeta) {
      OutMeta->MarkerFlags = N.MarkerFlags;
      OutMeta->GuestInstCount = N.GuestInstCount;
      OutMeta->DecodedSpanBytes = N.DecodedSpanBytes;
    }
    ++Stats_.Hits;
    return true;
  }
  ++Stats_.Misses;
  return false;
}

size_t ColdCIRPayloadCache::InvalidateAll() noexcept {
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    ClearAndRecycleNoRebuild(Idx);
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

size_t ColdCIRPayloadCache::InvalidatePage(uint64_t PageBase) noexcept {
  const uint64_t Page = PageBase & ~4095ULL;
  if (!PageMayHit(Page)) {
    return 0U;
  }
  size_t Removed = 0;
  for (uint32_t Idx = Head_; Idx != kInvalidSlotIdx;) {
    const uint32_t Next = Slots_[Idx].Next;
    const auto& N = Slots_[Idx];
    const bool Match =
        ColdFrontendReuseCache::PointInRange(N.EntryPC, Page, 4096ULL) ||
        ColdFrontendReuseCache::RangesOverlap(N.BasePC, N.RegionCodeSize, Page, 4096ULL) ||
        (N.HasPage2 && ColdFrontendReuseCache::RangesOverlap(N.Page2Base, N.Page2Size, Page, 4096ULL));
    if (Match) {
      ClearAndRecycleNoRebuild(Idx);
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

bool ColdCIRPayloadCache::ExportBatchSince(uint64_t SinceSeq,
                                           std::vector<uint8_t>& OutBlob,
                                           uint64_t* OutMaxSeq) const {
  OutBlob.clear();
  if (OutMaxSeq) {
    *OutMaxSeq = SinceSeq;
  }
  if (ActiveCount_ > kMaxBatchEntries) {
    return false;
  }
  size_t PayloadSize = 0U;
  uint32_t EntryCount = 0U;
  uint64_t MaxSeq = SinceSeq;
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    if (!N.Active || N.InsertSeq <= SinceSeq) continue;
    const size_t EntryBytes = sizeof(CCIREntryHeader) + N.Storage.size();
    if (EntryBytes > std::numeric_limits<size_t>::max() - PayloadSize) return false;
    PayloadSize += EntryBytes;
    if (N.InsertSeq > MaxSeq) MaxSeq = N.InsertSeq;
    ++EntryCount;
  }
  OutBlob.resize(sizeof(CCIRBatchHeader) + PayloadSize);
  size_t Off = sizeof(CCIRBatchHeader);
  for (uint32_t Idx = Tail_; Idx != kInvalidSlotIdx; Idx = Slots_[Idx].Prev) {
    const auto& N = Slots_[Idx];
    if (!N.Active || N.InsertSeq <= SinceSeq) continue;
    CCIREntryHeader EH {};
    EH.EntryMagic = kEntryMagic;
    EH.Flags = (N.HasPage2 ? kCCIRFlagHasPage2 : 0U) | (N.ReadOnlyMemory ? kCCIRFlagReadOnly : 0U);
    EH.EntryPC = N.EntryPC;
    EH.BasePC = N.BasePC;
    EH.RegionCodeSize = N.RegionCodeSize;
    EH.Page1Offset = N.Page1Offset;
    EH.Page1SpanBytes = N.Page1SpanBytes;
    EH.Page2Size = N.Page2Size;
    EH.Page2Base = N.Page2Base;
    EH.Page2Offset = N.Page2Offset;
    EH.Page2SpanBytes = N.Page2SpanBytes;
    EH.CodePageEpoch = N.CodePageEpoch;
    EH.SessionId = N.SessionId;
    EH.ModeFlags = N.ModeFlags;
    EH.PayloadSize = N.PayloadSize;
    EH.MarkerFlags = N.MarkerFlags;
    EH.GuestInstCount = N.GuestInstCount;
    EH.DecodedSpanBytes = N.DecodedSpanBytes;
    EH.Reserved = 0U;
    EH.P1Hash = N.P1Hash;
    EH.P2Hash = N.P2Hash;
    EH.PayloadHash = N.PayloadHash;
    std::memcpy(OutBlob.data() + Off, &EH, sizeof(EH));
    Off += sizeof(EH);
    std::memcpy(OutBlob.data() + Off, N.Storage.data(), N.Storage.size());
    Off += N.Storage.size();
  }
  CCIRBatchHeader BH {};
  BH.Magic = kBatchMagic;
  BH.Version = kBatchVersion;
  BH.EntryCount = EntryCount;
  BH.Flags = 0U;
  BH.TotalBytes = static_cast<uint64_t>(PayloadSize);
  BH.Checksum64 = ColdFrontendReuseCache::HashGuestBytes64(
      OutBlob.data() + sizeof(CCIRBatchHeader), PayloadSize);
  std::memcpy(OutBlob.data(), &BH, sizeof(BH));
  Stats_.ExportedEntries += EntryCount;
  if (OutMaxSeq) {
    *OutMaxSeq = MaxSeq;
  }
  return true;
}

bool ColdCIRPayloadCache::ImportBatchMerge(const uint8_t* Data,
                                           size_t Size,
                                           size_t* OutMergedCount,
                                           uint64_t OverrideSessionId) {
  return ImportBatch(Data, Size, OutMergedCount, OverrideSessionId);
}

bool ColdCIRPayloadCache::ImportBatch(const uint8_t* Data,
                                      size_t Size,
                                      size_t* OutImportedCount,
                                      uint64_t OverrideSessionId) {
  if (OutImportedCount) {
    *OutImportedCount = 0U;
  }
  if (MaxEntries_ == 0U || MaxTotalBytes_ == 0U || Data == nullptr ||
      Size < sizeof(CCIRBatchHeader)) {
    return false;
  }
  CCIRBatchHeader BH {};
  std::memcpy(&BH, Data, sizeof(BH));
  if (BH.Magic != kBatchMagic || BH.Version != kBatchVersion || BH.Flags != 0U ||
      BH.EntryCount > kMaxBatchEntries ||
      BH.TotalBytes != static_cast<uint64_t>(Size - sizeof(CCIRBatchHeader))) {
    return false;
  }
  if (ColdFrontendReuseCache::HashGuestBytes64(
          Data + sizeof(CCIRBatchHeader), static_cast<size_t>(BH.TotalBytes)) != BH.Checksum64) {
    return false;
  }

  // Zero-staging Pass 1: validate every entry in-place before mutating *this.
  size_t Off = sizeof(CCIRBatchHeader);
  for (uint32_t I = 0; I < BH.EntryCount; ++I) {
    if (Size - Off < sizeof(CCIREntryHeader)) return false;
    CCIREntryHeader EH {};
    std::memcpy(&EH, Data + Off, sizeof(EH));
    Off += sizeof(EH);
    if (EH.EntryMagic != kEntryMagic || EH.Reserved != 0U ||
        (EH.Flags & ~kCCIRFlagAllValid) != 0U ||
        EH.RegionCodeSize == 0U || EH.Page1SpanBytes == 0U || EH.PayloadSize == 0U ||
        EH.Page1Offset > EH.RegionCodeSize ||
        EH.Page1SpanBytes > EH.RegionCodeSize - EH.Page1Offset) {
      return false;
    }
    const bool HasPage2 = (EH.Flags & kCCIRFlagHasPage2) != 0U;
    if (!HasPage2 && (EH.Page2Base != 0ULL || EH.Page2Size != 0U ||
                      EH.Page2Offset != 0U || EH.Page2SpanBytes != 0U || EH.P2Hash != 0ULL)) {
      return false;
    }
    if (HasPage2 && (EH.Page2Size == 0U || EH.Page2SpanBytes == 0U ||
                     EH.Page2Offset > EH.Page2Size ||
                     EH.Page2SpanBytes > EH.Page2Size - EH.Page2Offset)) {
      return false;
    }
    const size_t Need = static_cast<size_t>(EH.Page1SpanBytes) +
                        static_cast<size_t>(EH.Page2SpanBytes) +
                        static_cast<size_t>(EH.PayloadSize);
    if (Need > Size - Off || Need > MaxSingleEntryBytes_ || Need > MaxTotalBytes_) {
      return false;
    }
    const uint8_t* P1Ptr = Data + Off;
    const uint8_t* P2Ptr = HasPage2 ? (Data + Off + EH.Page1SpanBytes) : nullptr;
    const uint8_t* PayPtr = Data + Off + EH.Page1SpanBytes + EH.Page2SpanBytes;
    Off += Need;
    if (EH.P1Hash != ColdFrontendReuseCache::HashGuestBytes64(P1Ptr, EH.Page1SpanBytes)) return false;
    if (HasPage2 && EH.P2Hash != ColdFrontendReuseCache::HashGuestBytes64(P2Ptr, EH.Page2SpanBytes)) return false;
    if (EH.PayloadHash != ColdFrontendReuseCache::HashGuestBytes64(PayPtr, EH.PayloadSize)) return false;
  }
  if (Off != Size) {
    return false;
  }

  // Pass 2: direct in-place commit into live slots.
  Off = sizeof(CCIRBatchHeader);
  for (uint32_t I = 0; I < BH.EntryCount; ++I) {
    CCIREntryHeader EH {};
    std::memcpy(&EH, Data + Off, sizeof(EH));
    Off += sizeof(EH);
    const bool HasPage2 = (EH.Flags & kCCIRFlagHasPage2) != 0U;
    const bool ReadOnly = (EH.Flags & kCCIRFlagReadOnly) != 0U;
    const uint64_t EffSession = (OverrideSessionId != 0ULL) ? OverrideSessionId : EH.SessionId;
    const uint8_t* P1Ptr = Data + Off;
    const uint8_t* P2Ptr = HasPage2 ? (Data + Off + EH.Page1SpanBytes) : nullptr;
    const uint8_t* PayPtr = Data + Off + EH.Page1SpanBytes + EH.Page2SpanBytes;
    const size_t Need = static_cast<size_t>(EH.Page1SpanBytes) +
                        static_cast<size_t>(EH.Page2SpanBytes) +
                        static_cast<size_t>(EH.PayloadSize);
    Off += Need;

    uint32_t Target = kInvalidSlotIdx;
    bool Replacing = false;
    if (ActiveCount_ > 0U && !PcIndex_.empty() && MayContainEntryPC(EH.EntryPC)) {
      const size_t Mask = PcIndex_.size() - 1U;
      for (size_t Pos = static_cast<size_t>(ColdFrontendReuseCache::MixPC64(EH.EntryPC)) & Mask;
           PcIndex_[Pos] != kInvalidSlotIdx;
           Pos = (Pos + 1U) & Mask) {
        const uint32_t Idx = PcIndex_[Pos];
        const auto& N = Slots_[Idx];
        if (N.EntryPC == EH.EntryPC && N.BasePC == EH.BasePC &&
            N.SessionId == EffSession && N.CodePageEpoch == EH.CodePageEpoch &&
            N.ReadOnlyMemory == ReadOnly && N.ModeFlags == EH.ModeFlags &&
            N.HasPage2 == HasPage2 && N.Page2Base == EH.Page2Base && N.Page2Size == EH.Page2Size) {
          Target = Idx;
          Replacing = true;
          break;
        }
      }
    }
    bool Evicted = false;
    if (Target == kInvalidSlotIdx) {
      if (ActiveCount_ >= MaxEntries_ || (ActiveCount_ > 0U && Need > MaxTotalBytes_ - TotalStorageBytes_)) {
        Target = SelectEvictionVictim();
        const size_t OldUsed = Slots_[Target].Storage.size();
        TotalStorageBytes_ = (TotalStorageBytes_ >= OldUsed) ? (TotalStorageBytes_ - OldUsed) : 0U;
        Slots_[Target].Storage.clear();
        Slots_[Target].ReuseToken = 0U;
        IndexErase(Target, Slots_[Target].EntryPC);
        ++Stats_.Evictions;
        Evicted = true;
        MoveToFront(Target);
        while (ActiveCount_ > 1U && Need > MaxTotalBytes_ - TotalStorageBytes_) {
          const uint32_t Extra = SelectEvictionVictim(Target);
          if (Extra == kInvalidSlotIdx || Extra == Target) break;
          IndexErase(Extra, Slots_[Extra].EntryPC);
          ClearAndRecycleNoRebuild(Extra);
          ++Stats_.Evictions;
        }
      } else {
        EnsureIndexCapacity();
        if (FreeHead_ != kInvalidSlotIdx) {
          Target = FreeHead_;
          FreeHead_ = Slots_[Target].Next;
        } else {
          if (Slots_.size() >= kInvalidSlotIdx) return false;
          Target = static_cast<uint32_t>(Slots_.size());
          Slots_.emplace_back();
        }
        Slots_[Target].Active = true;
        Slots_[Target].ReuseToken = 0U;
        ++ActiveCount_;
        PushFrontActive(Target);
      }
    } else {
      const size_t OldUsed = Slots_[Target].Storage.size();
      TotalStorageBytes_ = (TotalStorageBytes_ >= OldUsed) ? (TotalStorageBytes_ - OldUsed) : 0U;
      Slots_[Target].Storage.clear();
      Slots_[Target].ReuseToken = 0U;
      MoveToFront(Target);
      while (ActiveCount_ > 1U && Need > MaxTotalBytes_ - TotalStorageBytes_) {
        const uint32_t Extra = SelectEvictionVictim(Target);
        if (Extra == kInvalidSlotIdx || Extra == Target) break;
        IndexErase(Extra, Slots_[Extra].EntryPC);
        ClearAndRecycleNoRebuild(Extra);
        ++Stats_.Evictions;
        Evicted = true;
      }
    }

    auto& Dst = Slots_[Target];
    Dst.Storage.resize(Need);
    std::memcpy(Dst.Storage.data(), P1Ptr, EH.Page1SpanBytes);
    if (HasPage2) {
      std::memcpy(Dst.Storage.data() + EH.Page1SpanBytes, P2Ptr, EH.Page2SpanBytes);
    }
    std::memcpy(Dst.Storage.data() + EH.Page1SpanBytes + EH.Page2SpanBytes, PayPtr, EH.PayloadSize);
    TotalStorageBytes_ += Need;

    Dst.HasPage2 = HasPage2;
    Dst.ReadOnlyMemory = ReadOnly;
    Dst.EntryPC = EH.EntryPC;
    Dst.BasePC = EH.BasePC;
    Dst.RegionCodeSize = EH.RegionCodeSize;
    Dst.Page1Offset = EH.Page1Offset;
    Dst.Page1SpanBytes = EH.Page1SpanBytes;
    Dst.Page2Base = EH.Page2Base;
    Dst.Page2Size = EH.Page2Size;
    Dst.Page2Offset = EH.Page2Offset;
    Dst.Page2SpanBytes = EH.Page2SpanBytes;
    Dst.CodePageEpoch = EH.CodePageEpoch;
    Dst.ModeFlags = EH.ModeFlags;
    Dst.SessionId = EffSession;
    Dst.PayloadSize = EH.PayloadSize;
    Dst.MarkerFlags = EH.MarkerFlags;
    Dst.GuestInstCount = EH.GuestInstCount;
    Dst.DecodedSpanBytes = EH.DecodedSpanBytes;
    Dst.P1Hash = EH.P1Hash;
    Dst.P2Hash = EH.P2Hash;
    Dst.PayloadHash = EH.PayloadHash;
    Dst.InsertSeq = NextInsertSeq_++;

    if (!Replacing) {
      IndexInsert(Target);
    }
    if (Evicted) {
      RebuildFilters();
    } else if (!Replacing) {
      SetPcBloomBit(Dst.EntryPC);
      SetPageBloomForSlot(Dst);
    }
    ++Stats_.Stores;
    ++Stats_.ImportedEntries;
  }
  if (OutImportedCount) {
    *OutImportedCount = BH.EntryCount;
  }
  return true;
}

} // namespace Wafex::GuestIR
