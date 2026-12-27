// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/SharedAnonymousBacking.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <sys/mman.h>
#include <utility>

namespace FEXCore::CPU {
namespace {
  constexpr uint64_t GuestPageSize = 4096;
  constexpr uint32_t ValidProtectionMask = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write | WasmGuestAddressSpace::Execute;
  std::atomic<uint64_t> NextAddressSpaceIdentity {1};

  bool IsValidProtection(uint32_t Protection) noexcept {
    return (Protection & ~ValidProtectionMask) == 0;
  }

  bool IsWithinMaximumProtection(uint32_t Protection, uint32_t MaximumProtection) noexcept {
    return (Protection & ~MaximumProtection) == 0;
  }

  bool IsValidPageRange(uint64_t Base, uint64_t Length, uint64_t& End) noexcept {
    if (Length == 0 || (Base & (GuestPageSize - 1)) != 0 || (Length & (GuestPageSize - 1)) != 0 ||
        Length > std::numeric_limits<uint64_t>::max() - Base) {
      return false;
    }

    End = Base + Length;
    return true;
  }

  bool IsValidBackingRange(uint64_t Base, uint64_t Length) noexcept {
    return Length <= std::numeric_limits<uint64_t>::max() - Base;
  }

  bool SameOwner(const std::shared_ptr<void>& Left, const std::shared_ptr<void>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool SameSharedFileChunk(const std::shared_ptr<WasmGuestSharedFileChunk>& Left, const std::shared_ptr<WasmGuestSharedFileChunk>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool SameSharedAnonymousSource(const std::shared_ptr<const WasmGuestSharedAnonymousSource>& Left,
                                 const std::shared_ptr<const WasmGuestSharedAnonymousSource>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool SameAuxiliaryReadBacking(const std::shared_ptr<const WasmGuestAuxiliaryReadBacking>& Left,
                                const std::shared_ptr<const WasmGuestAuxiliaryReadBacking>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool IsValidAuxiliaryMapping(
    const std::shared_ptr<const WasmGuestAuxiliaryReadBacking>& AuxiliaryReadBacking, bool HasExplicitBackingBase,
    uint64_t BackingBase, uint64_t Length, uint32_t Protection, uint32_t MaximumProtection, bool Shared,
    const std::shared_ptr<void>& BackingOwner, bool BusError,
    const std::shared_ptr<WasmGuestPrivateFileState>& PrivateFileState,
    const std::shared_ptr<WasmGuestSharedFileChunk>& SharedFileChunk, bool GrowDown,
    const std::shared_ptr<const WasmGuestSharedAnonymousSource>& SharedAnonymousSource, bool WipeOnFork) noexcept {
    if (!AuxiliaryReadBacking) {
      return true;
    }
    constexpr uint32_t NoExecute = WasmGuestAddressSpace::Execute;
    const uint32_t RequestedWrite = (Protection | MaximumProtection) & WasmGuestAddressSpace::Write;
    return HasExplicitBackingBase && ((Protection | MaximumProtection) & NoExecute) == 0 &&
           (AuxiliaryReadBacking->IsWritable() ? Shared : RequestedWrite == 0) && !BackingOwner && !BusError &&
           !PrivateFileState && !SharedFileChunk && !GrowDown && !SharedAnonymousSource && !WipeOnFork &&
           AuxiliaryReadBacking->Contains(BackingBase, Length);
  }

  bool IsValidSharedAnonymousRange(const std::shared_ptr<const WasmGuestSharedAnonymousSource>& Source,
                                  const std::shared_ptr<void>& BackingOwner, uint64_t HostBase, uint64_t Length, bool Shared,
                                  bool BusError, bool GrowDown, const std::shared_ptr<const WasmGuestFileSource>& FileSource,
                                  const std::shared_ptr<WasmGuestPrivateFileState>& PrivateFileState,
                                  const std::shared_ptr<WasmGuestSharedFileChunk>& SharedFileChunk, uint64_t SharedAnonymousOffset) noexcept {
    if (!Source) {
      return SharedAnonymousOffset == 0;
    }
    if (!Shared || (BusError ? HostBase != 0 : HostBase == 0) || (SharedAnonymousOffset & (GuestPageSize - 1)) != 0 || GrowDown ||
        FileSource || PrivateFileState || SharedFileChunk ||
        !Source->OwnsBackingOwner(BackingOwner) || Length > std::numeric_limits<uint64_t>::max() - SharedAnonymousOffset) {
      return false;
    }
    if (BusError) {
      return SharedAnonymousOffset >= Source->Size();
    }
    if (SharedAnonymousOffset > Source->Size() || Length > Source->Size() - SharedAnonymousOffset ||
        SharedAnonymousOffset > std::numeric_limits<uint64_t>::max() - Source->HostBase()) {
      return false;
    }
    return HostBase == Source->HostBase() + SharedAnonymousOffset;
  }

  template<typename LeftType, typename RightType>
  bool CanMergeSharedAnonymousRanges(const LeftType& Left, uint64_t LeftBase, const RightType& Right) noexcept {
    if (!SameSharedAnonymousSource(Left.SharedAnonymousSource, Right.SharedAnonymousSource)) {
      return false;
    }
    if (!Left.SharedAnonymousSource) {
      return Left.SharedAnonymousOffset == 0 && Right.SharedAnonymousOffset == 0;
    }
    const uint64_t LeftLength = Left.End - LeftBase;
    return Left.SharedAnonymousOffset <= std::numeric_limits<uint64_t>::max() - LeftLength &&
           Left.SharedAnonymousOffset + LeftLength == Right.SharedAnonymousOffset;
  }

  bool IsValidSharedFileChunk(const std::shared_ptr<WasmGuestSharedFileChunk>& SharedFileChunk, const std::shared_ptr<void>& BackingOwner,
                              bool Shared, bool BusError, const std::shared_ptr<const WasmGuestFileSource>& FileSource) noexcept {
    if (!SharedFileChunk) {
      return true;
    }
    const std::shared_ptr<void> TypedOwner {SharedFileChunk};
    return Shared && !BusError && FileSource && BackingOwner && SameOwner(TypedOwner, BackingOwner);
  }

  bool SameFileSource(const std::shared_ptr<const WasmGuestFileSource>& Left, const std::shared_ptr<const WasmGuestFileSource>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool SamePrivateFileState(const std::shared_ptr<WasmGuestPrivateFileState>& Left, const std::shared_ptr<WasmGuestPrivateFileState>& Right) noexcept {
    return !Left.owner_before(Right) && !Right.owner_before(Left);
  }

  bool IsValidPrivateFileImage(const std::shared_ptr<const WasmGuestFileSource>& FileSource, bool Shared,
                               const std::shared_ptr<WasmGuestPrivateFileState>& PrivateFileState, uint64_t ImageOffset, uint64_t Length) noexcept {
    if (!PrivateFileState) {
      return ImageOffset == 0 && !(FileSource && FileSource->IsRegularFile() && !Shared);
    }
    return !Shared && FileSource && FileSource->IsRegularFile() && (ImageOffset & (GuestPageSize - 1)) == 0 &&
           ImageOffset <= PrivateFileState->Length() && Length <= PrivateFileState->Length() - ImageOffset;
  }

  template<typename LeftType, typename RightType>
  bool CanMergeFileRanges(const LeftType& Left, uint64_t LeftBase, const RightType& Right) noexcept {
    if (!SameFileSource(Left.FileSource, Right.FileSource)) {
      return false;
    }
    if (!Left.FileSource) {
      return true;
    }
    const uint64_t LeftLength = Left.End - LeftBase;
    return Left.FileOffset <= std::numeric_limits<uint64_t>::max() - LeftLength && Left.FileOffset + LeftLength == Right.FileOffset;
  }

  bool IsValidFileRange(const std::shared_ptr<const WasmGuestFileSource>& FileSource, uint64_t FileOffset, uint64_t Length) noexcept {
    if (!FileSource) {
      return FileOffset == 0;
    }
    return (FileOffset & (GuestPageSize - 1)) == 0 && Length <= std::numeric_limits<uint64_t>::max() - FileOffset;
  }

  template<typename LeftType, typename RightType>
  bool CanMergePrivateFileState(const LeftType& Left, uint64_t LeftLength, const RightType& Right) noexcept {
    if (!SamePrivateFileState(Left.PrivateFileState, Right.PrivateFileState)) {
      return false;
    }
    if (!Left.PrivateFileState) {
      return Left.PrivateFileImageOffset == 0 && Right.PrivateFileImageOffset == 0;
    }
    return Left.PrivateFileImageOffset <= std::numeric_limits<uint64_t>::max() - LeftLength &&
           Left.PrivateFileImageOffset + LeftLength == Right.PrivateFileImageOffset;
  }

  template<typename RegionType>
  bool Overlaps(uint64_t RegionStart, const RegionType& Region, uint64_t Base, uint64_t End) noexcept {
    return RegionStart < End && Region.End > Base;
  }
  template<typename RegionType>
  bool CanMergeAdjacentRegions(uint64_t PreviousStart, const RegionType& Previous,
                               uint64_t CurrentStart, const RegionType& Current) noexcept {
    const uint64_t PreviousHostEnd = Previous.HostBase + (Previous.End - PreviousStart);
    return Previous.End == CurrentStart && Previous.Protection == Current.Protection &&
           Previous.MaximumProtection == Current.MaximumProtection && Previous.BusError == Current.BusError &&
           Previous.WipeOnFork == Current.WipeOnFork && Previous.DontFork == Current.DontFork &&
           Previous.Shared == Current.Shared && Previous.GrowDown == Current.GrowDown &&
           Previous.LazyUnbacked == Current.LazyUnbacked &&
           CanMergeSharedAnonymousRanges(Previous, PreviousStart, Current) &&
           CanMergeFileRanges(Previous, PreviousStart, Current) &&
           CanMergePrivateFileState(Previous, Previous.End - PreviousStart, Current) &&
           SameAuxiliaryReadBacking(Previous.AuxiliaryReadBacking, Current.AuxiliaryReadBacking) &&
           SameSharedFileChunk(Previous.SharedFileChunk, Current.SharedFileChunk) &&
           (Previous.LazyUnbacked || PreviousHostEnd == Current.HostBase) &&
           SameOwner(Previous.BackingOwner, Current.BackingOwner);
  }
} // namespace

struct WasmGuestAddressSpace::PreparedGrowthStorage final {
  using RegionMap = std::map<uint64_t, Region>;

  std::shared_ptr<const Snapshot> OriginalState;
  std::vector<RegionMap::node_type> SpareNodes;
  std::vector<std::shared_ptr<const void>> RetiredOwners;
  uint64_t Device {};
  uint64_t Inode {};
  uint64_t OldRoundedEOF {};
  uint64_t MaximumRoundedEOF {};
};

WasmGuestAddressSpace::WasmGuestAddressSpace()
  : Identity {NextAddressSpaceIdentity.fetch_add(1, std::memory_order_relaxed)}
  , SharedFileBacking {std::make_shared<WasmGuestSharedFileBacking>()}
  , State {std::make_shared<Snapshot>()} {}

WasmGuestAddressSpace::~WasmGuestAddressSpace() {
  auto* RP = FlatReadPages.exchange(nullptr, std::memory_order_acq_rel);
  auto* WP = FlatWritePages.exchange(nullptr, std::memory_order_acq_rel);
  auto* DF = FlatDirtyFlags.exchange(nullptr, std::memory_order_acq_rel);
  auto* BM = TrackedCodeBitmap32.exchange(nullptr, std::memory_order_acq_rel);
  delete[] RP;
  delete[] WP;
  delete[] DF;
  delete[] BM;
}

namespace {
std::atomic<uint64_t>* GetOrCreateFlatPageTable(std::atomic<std::atomic<uint64_t>*>& Slot, size_t Count) noexcept {
  if (auto* Existing = Slot.load(std::memory_order_acquire)) {
    return Existing;
  }
  auto* Allocated = new (std::nothrow) std::atomic<uint64_t>[Count] {};
  if (Allocated == nullptr) {
    return nullptr;
  }
  std::atomic<uint64_t>* Expected = nullptr;
  if (Slot.compare_exchange_strong(Expected, Allocated, std::memory_order_release, std::memory_order_acquire)) {
    return Allocated;
  }
  delete[] Allocated;
  return Expected;
}
} // namespace

std::atomic<uint64_t>* WasmGuestAddressSpace::GetOrCreateFlatReadPages() const noexcept {
  return GetOrCreateFlatPageTable(FlatReadPages, Flat32PageCount);
}

std::atomic<uint64_t>* WasmGuestAddressSpace::GetOrCreateFlatWritePages() const noexcept {
  return GetOrCreateFlatPageTable(FlatWritePages, Flat32PageCount);
}

std::atomic<uint8_t>* WasmGuestAddressSpace::GetOrCreateFlatDirtyFlags() const noexcept {
  if (auto* Existing = FlatDirtyFlags.load(std::memory_order_acquire)) {
    return Existing;
  }
  auto* Allocated = new (std::nothrow) std::atomic<uint8_t>[Flat32PageCount] {};
  if (Allocated == nullptr) {
    return nullptr;
  }
  std::atomic<uint8_t>* Expected = nullptr;
  if (FlatDirtyFlags.compare_exchange_strong(Expected, Allocated, std::memory_order_release, std::memory_order_acquire)) {
    return Allocated;
  }
  delete[] Allocated;
  return Expected;
}

void WasmGuestAddressSpace::InvalidateFlat32RangeLocked(uint64_t Base, uint64_t End) noexcept {
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (Base >= Flat32Limit || End <= Base) {
    return;
  }
  auto* RP = FlatReadPages.load(std::memory_order_acquire);
  auto* WP = FlatWritePages.load(std::memory_order_acquire);
  if (RP == nullptr && WP == nullptr) {
    return;
  }
  const uint64_t ClampedEnd = std::min(End, Flat32Limit);
  const size_t First = static_cast<size_t>(Base >> WasmMemoryPageShift);
  const size_t Last = static_cast<size_t>(std::min<uint64_t>((ClampedEnd + WasmMemoryPageMask) >> WasmMemoryPageShift, Flat32PageCount));
  if (RP != nullptr) {
    for (size_t p = First; p < Last; ++p) {
      RP[p].store(0, std::memory_order_relaxed);
    }
  }
  if (WP != nullptr) {
    for (size_t p = First; p < Last; ++p) {
      WP[p].store(0, std::memory_order_relaxed);
    }
  }
}

namespace {
uint64_t* GetOrCreateFlat32Bitmap(std::atomic<uint64_t*>& Slot, size_t Words) noexcept {
  if (auto* Existing = Slot.load(std::memory_order_acquire)) {
    return Existing;
  }
  auto* Allocated = new (std::nothrow) uint64_t[Words] {};
  if (Allocated == nullptr) {
    return nullptr;
  }
  uint64_t* Expected = nullptr;
  if (Slot.compare_exchange_strong(Expected, Allocated, std::memory_order_release, std::memory_order_acquire)) {
    return Allocated;
  }
  delete[] Allocated;
  return Expected;
}

template<typename RegionMapT, typename CallbackT>
void ForEachSharedAliasPage(const RegionMapT& Regions, uint64_t SourceBase, const typename RegionMapT::mapped_type& SourceRegion,
                            uint64_t SourcePage, uint32_t RequiredProtection, CallbackT&& Callback) noexcept {
  if (!SourceRegion.Shared || SourcePage < SourceBase || SourcePage >= SourceRegion.End) {
    return;
  }
  const uint64_t OffsetInSource = SourcePage - SourceBase;
  const bool HasRegularFile = SourceRegion.FileSource && SourceRegion.FileSource->IsRegularFile();
  const uint64_t SourceFileOff = HasRegularFile ? (SourceRegion.FileOffset + OffsetInSource) : 0;
  const bool HasSharedAnon = static_cast<bool>(SourceRegion.SharedAnonymousSource);
  const uint64_t SourceAnonOff = HasSharedAnon ? (SourceRegion.SharedAnonymousOffset + OffsetInSource) : 0;
  const bool HasPrimaryBacking = !SourceRegion.AuxiliaryReadBacking && !SourceRegion.LazyUnbacked;
  const uint64_t SourceHostAddr = HasPrimaryBacking ? (SourceRegion.HostBase + OffsetInSource) : 0;

  for (const auto& [OtherBase, Other] : Regions) {
    if (!Other.Shared || Other.BusError || Other.LazyUnbacked ||
        !WasmGuestAddressSpace::HasEffectiveProtection(Other.Protection, RequiredProtection)) {
      continue;
    }
    const uint64_t OtherLen = Other.End - OtherBase;
    uint64_t AliasPage = 0;
    bool Matched = false;
    if (HasRegularFile && Other.FileSource && Other.FileSource->IsRegularFile() &&
        Other.FileSource->GetDevice() == SourceRegion.FileSource->GetDevice() &&
        Other.FileSource->GetInode() == SourceRegion.FileSource->GetInode() &&
        SourceFileOff >= Other.FileOffset && (SourceFileOff - Other.FileOffset) < OtherLen) {
      AliasPage = OtherBase + (SourceFileOff - Other.FileOffset);
      Matched = true;
    } else if (HasSharedAnon && Other.SharedAnonymousSource == SourceRegion.SharedAnonymousSource &&
               SourceAnonOff >= Other.SharedAnonymousOffset && (SourceAnonOff - Other.SharedAnonymousOffset) < OtherLen) {
      AliasPage = OtherBase + (SourceAnonOff - Other.SharedAnonymousOffset);
      Matched = true;
    } else if (HasPrimaryBacking && !Other.AuxiliaryReadBacking &&
               SourceHostAddr >= Other.HostBase && (SourceHostAddr - Other.HostBase) < OtherLen) {
      AliasPage = OtherBase + (SourceHostAddr - Other.HostBase);
      Matched = true;
    }
    if (Matched && AliasPage != SourcePage) {
      Callback(AliasPage & ~WasmMemoryPageMask);
    }
  }
}

void AppendSmcRange(std::span<WasmGuestAddressSpace::SmcInvalidationRange> OutRanges, size_t& Count, bool& Overflowed,
                    uint64_t PageBase) noexcept {
  if (Count > 0) {
    auto& Last = OutRanges[Count - 1];
    if (Last.Base <= PageBase && PageBase < Last.Base + Last.Length) {
      return;
    }
    if (Last.Base + Last.Length == PageBase) {
      Last.Length += WasmMemoryPageSize;
      return;
    }
  }
  for (size_t i = 0; i < Count; ++i) {
    if (OutRanges[i].Base <= PageBase && PageBase < OutRanges[i].Base + OutRanges[i].Length) {
      return;
    }
  }
  if (Count < OutRanges.size()) {
    OutRanges[Count++] = {PageBase, WasmMemoryPageSize};
  } else {
    Overflowed = true;
  }
}
} // namespace

bool WasmGuestAddressSpace::IsTrackedCodePageLocked(uint64_t GuestPage) const noexcept {
  if (__builtin_expect(TrackedCodePageCount.load(std::memory_order_acquire) == 0, 1)) {
    return false;
  }
  const uint64_t AlignedPage = GuestPage & ~WasmMemoryPageMask;
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (AlignedPage < Flat32Limit) {
    const auto* BM = TrackedCodeBitmap32.load(std::memory_order_acquire);
    if (BM == nullptr) {
      return false;
    }
    const size_t PageIdx = static_cast<size_t>(AlignedPage >> WasmMemoryPageShift);
    return ((BM[PageIdx >> 6] >> (PageIdx & 63)) & 1ULL) != 0;
  }
  if (TrackedHighCodePageCount.load(std::memory_order_acquire) == 0) {
    return false;
  }
  return std::binary_search(TrackedHighCodePages.begin(), TrackedHighCodePages.end(), AlignedPage);
}

bool WasmGuestAddressSpace::HasTrackedCodePageInRangeLocked(uint64_t GuestAddress, uint64_t Length) const noexcept {
  if (__builtin_expect(Length == 0 || TrackedCodePageCount.load(std::memory_order_acquire) == 0, 1)) {
    return false;
  }
  const uint64_t LastByte = (Length - 1 > std::numeric_limits<uint64_t>::max() - GuestAddress)
                              ? std::numeric_limits<uint64_t>::max()
                              : (GuestAddress + Length - 1);
  const uint64_t FirstPage = GuestAddress & ~WasmMemoryPageMask;
  const uint64_t LastPage = LastByte & ~WasmMemoryPageMask;
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;

  if (FirstPage < Flat32Limit) {
    if (const auto* BM = TrackedCodeBitmap32.load(std::memory_order_acquire)) {
      const size_t StartIdx = static_cast<size_t>(FirstPage >> WasmMemoryPageShift);
      const size_t EndIdx = static_cast<size_t>(std::min<uint64_t>(LastPage, Flat32Limit - WasmMemoryPageSize) >> WasmMemoryPageShift);
      const size_t StartWord = StartIdx >> 6;
      const size_t EndWord = EndIdx >> 6;
      for (size_t w = StartWord; w <= EndWord; ++w) {
        uint64_t Word = BM[w];
        if (Word == 0) {
          continue;
        }
        if (w == StartWord) {
          Word &= (~uint64_t {0}) << (StartIdx & 63);
        }
        if (w == EndWord) {
          const uint32_t TopBit = static_cast<uint32_t>(EndIdx & 63);
          if (TopBit < 63) {
            Word &= (uint64_t {1} << (TopBit + 1)) - 1;
          }
        }
        if (Word != 0) {
          return true;
        }
      }
    }
  }

  if (LastPage >= Flat32Limit && TrackedHighCodePageCount.load(std::memory_order_acquire) != 0) {
    const uint64_t HighFirst = std::max<uint64_t>(FirstPage, Flat32Limit);
    const auto It = std::lower_bound(TrackedHighCodePages.begin(), TrackedHighCodePages.end(), HighFirst);
    if (It != TrackedHighCodePages.end() && *It <= LastPage) {
      return true;
    }
  }
  return false;
}

bool WasmGuestAddressSpace::MarkCodePagesAndCheckGeneration(std::span<const uint64_t> CodePages,
                                                            uint64_t ExpectedGeneration) noexcept {
  if (CodePages.empty()) {
    return CodeWriteGeneration.load(std::memory_order_acquire) == ExpectedGeneration;
  }

  // Ensure the 32-bit bitmap exists outside WasmGuestMemoryGuard if any low
  // page is present (or a shared alias might land below 4 GiB).
  bool NeedLowBitmap = false;
  for (const uint64_t RawPage : CodePages) {
    if ((RawPage & ~WasmMemoryPageMask) < (uint64_t {1} << 32)) {
      NeedLowBitmap = true;
      break;
    }
  }
  if (NeedLowBitmap && TrackedCodeBitmap32.load(std::memory_order_acquire) == nullptr) {
    (void)GetOrCreateFlat32Bitmap(TrackedCodeBitmap32, Flat32BitmapWords);
  }

  // Pre-allocate spare capacity for TrackedHighCodePages outside the guard so
  // no allocator call or deallocation ever runs while holding WasmGuestMemoryGuard.
  size_t NeededHighCapacity = 0;
  for (;;) {
    std::vector<uint64_t> SpareHigh;
    if (NeededHighCapacity != 0) {
      try {
        SpareHigh.reserve(NeededHighCapacity);
      } catch (...) {
        static constexpr char OomMsg[] = "[fex-compile-fail] reason=mtrack_spare_high_oom\n";
        const auto Ignored = ::write(STDERR_FILENO, OomMsg, sizeof(OomMsg) - 1);
        (void)Ignored;
        return false;
      }
    }

    bool RetryForStorage = false;
    bool NeedLowRetry = false;
    std::vector<uint64_t> RetiredHigh;
    bool GenMatched = true;
    {
      WasmGuestMemoryGuard Guard;
      if (CodeWriteGeneration.load(std::memory_order_acquire) != ExpectedGeneration) {
        GenMatched = false;
      } else if (State->PermissionsEnabled) {
        if (!SpareHigh.empty() || NeededHighCapacity > TrackedHighCodePages.capacity()) {
          if (SpareHigh.capacity() > TrackedHighCodePages.capacity()) {
            SpareHigh.assign(TrackedHighCodePages.begin(), TrackedHighCodePages.end());
            RetiredHigh = std::move(TrackedHighCodePages);
            TrackedHighCodePages = std::move(SpareHigh);
          }
        }

        auto* LowBitmap = TrackedCodeBitmap32.load(std::memory_order_acquire);
        auto* FlatWP = FlatWritePages.load(std::memory_order_acquire);
        bool AddedAny = false;

        auto TrackWritablePageLocked = [&](uint64_t Page) noexcept -> bool {
          constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
          if (Page < Flat32Limit) {
            if (LowBitmap == nullptr) {
              NeedLowRetry = true;
              return false;
            }
            const size_t PageIdx = static_cast<size_t>(Page >> WasmMemoryPageShift);
            const uint64_t Bit = uint64_t {1} << (PageIdx & 63);
            if ((LowBitmap[PageIdx >> 6] & Bit) == 0) {
              LowBitmap[PageIdx >> 6] |= Bit;
              TrackedCodePageCount.fetch_add(1, std::memory_order_release);
              if (FlatWP != nullptr) {
                FlatWP[PageIdx].store(0, std::memory_order_release);
              }
              AddedAny = true;
            }
            return true;
          }
          const auto It = std::lower_bound(TrackedHighCodePages.begin(), TrackedHighCodePages.end(), Page);
          if (It != TrackedHighCodePages.end() && *It == Page) {
            return true;
          }
          if (TrackedHighCodePages.size() == TrackedHighCodePages.capacity()) {
            NeededHighCapacity = std::max<size_t>(64, TrackedHighCodePages.capacity() * 2 + CodePages.size());
            RetryForStorage = true;
            return false;
          }
          TrackedHighCodePages.insert(It, Page);
          TrackedHighCodePageCount.fetch_add(1, std::memory_order_release);
          TrackedCodePageCount.fetch_add(1, std::memory_order_release);
          AddedAny = true;
          return true;
        };

        const auto& Regions = State->Regions;
        for (const uint64_t RawPage : CodePages) {
          const uint64_t Page = RawPage & ~WasmMemoryPageMask;
          auto RegionIt = Regions.upper_bound(Page);
          if (RegionIt != Regions.begin()) {
            auto Prev = std::prev(RegionIt);
            if (Prev->second.End > Page) {
              RegionIt = Prev;
            }
          }
          if (RegionIt == Regions.end() || RegionIt->first > Page || RegionIt->second.End <= Page) {
            continue;
          }
          const Region& R = RegionIt->second;
          if (HasEffectiveProtection(R.Protection, Write)) {
            if (!TrackWritablePageLocked(Page)) {
              break;
            }
          }
          if (R.Shared) {
            bool AliasOk = true;
            ForEachSharedAliasPage(Regions, RegionIt->first, R, Page, Write, [&](uint64_t AliasPage) noexcept {
              if (AliasOk && !TrackWritablePageLocked(AliasPage)) {
                AliasOk = false;
              }
            });
            if (!AliasOk) {
              break;
            }
          }
        }

        if (AddedAny) {
          WafexBumpGuestMemoryCacheEpoch();
        }
      }
    }
    // RetiredHigh and SpareHigh destruct outside WasmGuestMemoryGuard.
    if (!GenMatched) {
      return false;
    }
    if (NeedLowRetry) {
      if (GetOrCreateFlat32Bitmap(TrackedCodeBitmap32, Flat32BitmapWords) == nullptr) {
        return false;
      }
      continue;
    }
    if (RetryForStorage) {
      continue;
    }
    return true;
  }
}

size_t WasmGuestAddressSpace::ConsumeTrackedCodePagesLocked(uint64_t GuestAddress, uint64_t Length,
                                                            std::span<SmcInvalidationRange> OutRanges,
                                                            bool& OutOverflowed,
                                                            const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  OutOverflowed = false;
  if (__builtin_expect(Length == 0 || TrackedCodePageCount.load(std::memory_order_acquire) == 0, 1)) {
    return 0;
  }

  const uint64_t LastByte = (Length - 1 > std::numeric_limits<uint64_t>::max() - GuestAddress)
                              ? std::numeric_limits<uint64_t>::max()
                              : (GuestAddress + Length - 1);
  const uint64_t FirstPage = GuestAddress & ~WasmMemoryPageMask;
  const uint64_t LastPage = LastByte & ~WasmMemoryPageMask;
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;

  size_t OutCount = 0;
  bool RemovedAny = false;
  const auto& Regions = State->Regions;

  auto RecordRemovedPage = [&](uint64_t Page) noexcept {
    RemovedAny = true;
    AppendSmcRange(OutRanges, OutCount, OutOverflowed, Page);
    auto RegionIt = Regions.upper_bound(Page);
    if (RegionIt != Regions.begin()) {
      auto Prev = std::prev(RegionIt);
      if (Prev->second.End > Page) {
        RegionIt = Prev;
      }
    }
    if (RegionIt != Regions.end() && RegionIt->first <= Page && RegionIt->second.End > Page && RegionIt->second.Shared) {
      ForEachSharedAliasPage(Regions, RegionIt->first, RegionIt->second, Page, Execute, [&](uint64_t AliasPage) noexcept {
        AppendSmcRange(OutRanges, OutCount, OutOverflowed, AliasPage);
      });
    }
  };

  if (FirstPage < Flat32Limit) {
    if (auto* BM = TrackedCodeBitmap32.load(std::memory_order_acquire)) {
      const size_t StartIdx = static_cast<size_t>(FirstPage >> WasmMemoryPageShift);
      const size_t EndIdx = static_cast<size_t>(std::min<uint64_t>(LastPage, Flat32Limit - WasmMemoryPageSize) >> WasmMemoryPageShift);
      const size_t StartWord = StartIdx >> 6;
      const size_t EndWord = EndIdx >> 6;
      for (size_t w = StartWord; w <= EndWord; ++w) {
        uint64_t Word = BM[w];
        if (Word == 0) {
          continue;
        }
        uint64_t Mask = ~uint64_t {0};
        if (w == StartWord) {
          Mask &= (~uint64_t {0}) << (StartIdx & 63);
        }
        if (w == EndWord) {
          const uint32_t TopBit = static_cast<uint32_t>(EndIdx & 63);
          if (TopBit < 63) {
            Mask &= (uint64_t {1} << (TopBit + 1)) - 1;
          }
        }
        uint64_t Matched = Word & Mask;
        if (Matched == 0) {
          continue;
        }
        BM[w] = Word & ~Matched;
        const uint32_t ClearedBits = static_cast<uint32_t>(__builtin_popcountll(Matched));
        TrackedCodePageCount.fetch_sub(ClearedBits, std::memory_order_release);
        while (Matched != 0) {
          const uint32_t Bit = static_cast<uint32_t>(__builtin_ctzll(Matched));
          Matched &= Matched - 1;
          const uint64_t Page = (static_cast<uint64_t>(w) * 64 + Bit) << WasmMemoryPageShift;
          RecordRemovedPage(Page);
        }
      }
    }
  }

  if (LastPage >= Flat32Limit && TrackedHighCodePageCount.load(std::memory_order_acquire) != 0) {
    const uint64_t HighFirst = std::max<uint64_t>(FirstPage, Flat32Limit);
    auto BeginIt = std::lower_bound(TrackedHighCodePages.begin(), TrackedHighCodePages.end(), HighFirst);
    auto EndIt = std::upper_bound(BeginIt, TrackedHighCodePages.end(), LastPage);
    if (BeginIt != EndIt) {
      const uint32_t RemovedCount = static_cast<uint32_t>(EndIt - BeginIt);
      for (auto It = BeginIt; It != EndIt; ++It) {
        RecordRemovedPage(*It);
      }
      TrackedHighCodePages.erase(BeginIt, EndIt);
      TrackedHighCodePageCount.fetch_sub(RemovedCount, std::memory_order_release);
      TrackedCodePageCount.fetch_sub(RemovedCount, std::memory_order_release);
    }
  }

  if (RemovedAny) {
    CodeWriteGeneration.fetch_add(1, std::memory_order_acq_rel);
  }
  return OutCount;
}

WasmGuestSharedFileBacking& WasmGuestAddressSpace::GetSharedFileBacking() noexcept {
  return *SharedFileBacking;
}

void WasmGuestAddressSpace::MergeAdjacent(Snapshot& State) noexcept {
  auto Previous = State.Regions.begin();
  if (Previous == State.Regions.end()) {
    return;
  }

  auto Current = std::next(Previous);
  while (Current != State.Regions.end()) {
    if (CanMergeAdjacentRegions(Previous->first, Previous->second, Current->first, Current->second)) {
      Previous->second.End = Current->second.End;
      Current = State.Regions.erase(Current);
    } else {
      Previous = Current;
      ++Current;
    }
  }
}

template<typename RegionMap>
bool HasRegionOverlap(const RegionMap& Regions, uint64_t Base, uint64_t End) noexcept {
  auto It = Regions.upper_bound(Base);
  if (It != Regions.begin() && Overlaps(std::prev(It)->first, std::prev(It)->second, Base, End)) {
    return true;
  }
  return It != Regions.end() && Overlaps(It->first, It->second, Base, End);
}

template<typename RegionMap>
auto FirstOverlappingRegion(RegionMap& Regions, uint64_t Base, uint64_t End) noexcept {
  auto It = Regions.upper_bound(Base);
  if (It != Regions.begin()) {
    auto Prev = std::prev(It);
    if (Prev->second.End > Base) {
      It = Prev;
    }
  }
  if (It != Regions.end() && It->first < End && Overlaps(It->first, It->second, Base, End)) {
    return It;
  }
  return Regions.end();
}

template<typename RegionMap, typename RegionT>
void MergeRegionsAround(RegionMap& Regions, uint64_t Base, uint64_t End) noexcept {
  auto It = Regions.upper_bound(Base);
  if (It != Regions.begin()) {
    auto Prev = std::prev(It);
    if (Prev->second.End >= Base) {
      It = Prev;
    }
  }
  if (It != Regions.begin()) {
    --It;
  }
  while (It != Regions.end() && It->first <= End) {
    auto Next = std::next(It);
    if (Next == Regions.end()) {
      break;
    }
    if (CanMergeAdjacentRegions(It->first, It->second, Next->first, Next->second)) {
      It->second.End = Next->second.End;
      Regions.erase(Next);
    } else {
      ++It;
    }
  }
  (void)sizeof(RegionT);
}

template<typename RegionMap, typename RegionT>
void TrimRightEdge(const RegionT& Existing, uint64_t RegionStart, uint64_t End, RegionMap& Regions) {
  if (Existing.End <= End) {
    return;
  }
  RegionT Right = Existing;
  if (!Right.BusError && !Right.LazyUnbacked) {
    Right.HostBase += End - RegionStart;
  }
  if (Right.FileSource) {
    Right.FileOffset += End - RegionStart;
  }
  if (Right.PrivateFileState) {
    Right.PrivateFileImageOffset += End - RegionStart;
  }
  if (Right.SharedAnonymousSource) {
    Right.SharedAnonymousOffset += End - RegionStart;
  }
  Regions.emplace(End, std::move(Right));
}

int WasmGuestAddressSpace::MapSnapshot(Snapshot& State, uint64_t Base, uint64_t End, uint64_t HostBase, uint32_t Protection,
                                       uint32_t MaximumProtection, bool Replace, const std::shared_ptr<void>& BackingOwner, bool BusError,
                                       bool Shared, const std::shared_ptr<const WasmGuestFileSource>& FileSource, uint64_t FileOffset,
                                       const std::shared_ptr<WasmGuestPrivateFileState>& PrivateFileState, uint64_t PrivateFileImageOffset,
                                       const std::shared_ptr<WasmGuestSharedFileChunk>& SharedFileChunk, bool GrowDown,
                                       const std::shared_ptr<const WasmGuestSharedAnonymousSource>& SharedAnonymousSource,
                                       uint64_t SharedAnonymousOffset, bool WipeOnFork, bool DontFork,
                                       const std::shared_ptr<const WasmGuestAuxiliaryReadBacking>& AuxiliaryReadBacking,
                                       bool HasExplicitBackingBase, bool LazyUnbacked) {
  if (!IsValidProtection(Protection) || !IsValidProtection(MaximumProtection)) {
    return -EINVAL;
  }
  if (LazyUnbacked && (Protection != 0 || Shared || BusError || FileSource || BackingOwner || AuxiliaryReadBacking || HostBase != 0)) {
    return -EINVAL;
  }
  if (!IsValidFileRange(FileSource, FileOffset, End - Base)) {
    return -EINVAL;
  }
  if (WipeOnFork && (Shared || BusError || FileSource)) {
    return -EINVAL;
  }
  if (!IsValidPrivateFileImage(FileSource, Shared, PrivateFileState, PrivateFileImageOffset, End - Base)) {
    return -EINVAL;
  }
  if (!IsValidSharedFileChunk(SharedFileChunk, BackingOwner, Shared, BusError, FileSource)) {
    return -EINVAL;
  }
  if (!IsValidSharedAnonymousRange(SharedAnonymousSource, BackingOwner, HostBase, End - Base, Shared, BusError, GrowDown, FileSource,
                                   PrivateFileState, SharedFileChunk, SharedAnonymousOffset)) {
    return -EINVAL;
  }
  if (!IsValidAuxiliaryMapping(AuxiliaryReadBacking, HasExplicitBackingBase, HostBase, End - Base, Protection, MaximumProtection,
                                   Shared, BackingOwner, BusError,
                                   PrivateFileState, SharedFileChunk, GrowDown, SharedAnonymousSource, WipeOnFork)) {
    return -EINVAL;
  }
  if (GrowDown && (Shared || BusError || FileSource || !BackingOwner)) {
    return -EINVAL;
  }
  if (!IsWithinMaximumProtection(Protection, MaximumProtection)) {
    return -EACCES;
  }

  if (Shared && !BusError && FileSource) {
    State.HasSharedFileMappings = true;
  }

  if (!Replace) {
    auto It = State.Regions.upper_bound(Base);
    if (It != State.Regions.begin() && Overlaps(std::prev(It)->first, std::prev(It)->second, Base, End)) {
      return -EEXIST;
    }
    if (It != State.Regions.end() && Overlaps(It->first, It->second, Base, End)) {
      return -EEXIST;
    }
    auto Inserted = State.Regions.emplace_hint(
        It, Base,
        Region {End, HostBase, static_cast<uint8_t>(Protection), BackingOwner, BusError, MaximumProtection, Shared,
                FileSource, FileOffset, PrivateFileState, PrivateFileImageOffset, SharedFileChunk, GrowDown,
                SharedAnonymousSource, SharedAnonymousOffset, WipeOnFork, DontFork, AuxiliaryReadBacking,
                LazyUnbacked});
    if (Inserted != State.Regions.begin()) {
      auto Prev = std::prev(Inserted);
      if (CanMergeAdjacentRegions(Prev->first, Prev->second, Inserted->first, Inserted->second)) {
        Prev->second.End = Inserted->second.End;
        State.Regions.erase(Inserted);
        Inserted = Prev;
      }
    }
    auto Next = std::next(Inserted);
    if (Next != State.Regions.end() &&
        CanMergeAdjacentRegions(Inserted->first, Inserted->second, Next->first, Next->second)) {
      Inserted->second.End = Next->second.End;
      State.Regions.erase(Next);
    }
    return 0;
  }

  std::map<uint64_t, Region> Updated;
  auto It = FirstOverlappingRegion(State.Regions, Base, End);
  while (It != State.Regions.end() && It->first < End) {
    const uint64_t RegionStart = It->first;
    Region Existing = std::move(It->second);
    if (RegionStart < Base) {
      Region Left = Existing;
      Left.End = Base;
      It->second = std::move(Left);
      ++It;
    } else {
      It = State.Regions.erase(It);
    }
    TrimRightEdge<decltype(State.Regions), Region>(Existing, RegionStart, End, State.Regions);
  }

  State.Regions.emplace(Base, Region {End, HostBase, static_cast<uint8_t>(Protection), BackingOwner, BusError, MaximumProtection, Shared,
                                      FileSource, FileOffset, PrivateFileState, PrivateFileImageOffset, SharedFileChunk, GrowDown,
                                      SharedAnonymousSource, SharedAnonymousOffset, WipeOnFork, DontFork, AuxiliaryReadBacking,
                                      LazyUnbacked});
  MergeRegionsAround<decltype(State.Regions), Region>(State.Regions, Base, End);
  return 0;
}

int WasmGuestAddressSpace::UnmapSnapshot(Snapshot& State, uint64_t Base, uint64_t End) {
  auto It = FirstOverlappingRegion(State.Regions, Base, End);
  while (It != State.Regions.end() && It->first < End) {
    const uint64_t RegionStart = It->first;
    Region Existing = std::move(It->second);
    if (RegionStart < Base) {
      Region Left = Existing;
      Left.End = Base;
      It->second = std::move(Left);
      ++It;
    } else {
      It = State.Regions.erase(It);
    }
    TrimRightEdge<decltype(State.Regions), Region>(Existing, RegionStart, End, State.Regions);
  }
  return 0;
}

bool WasmGuestAddressSpace::IsFullyMapped(const Snapshot& State, uint64_t Base, uint64_t End) noexcept {
  auto RegionIt = State.Regions.upper_bound(Base);
  if (RegionIt != State.Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > Base) {
      RegionIt = Previous;
    }
  }

  uint64_t Cursor = Base;
  while (Cursor < End) {
    if (RegionIt == State.Regions.end() || RegionIt->first > Cursor || RegionIt->second.End <= Cursor) {
      return false;
    }

    Cursor = std::min(End, RegionIt->second.End);
    ++RegionIt;
  }
  return true;
}

int WasmGuestAddressSpace::ProtectSnapshot(Snapshot& State, uint64_t Base, uint64_t End, uint32_t Protection) {
  if (!IsFullyMapped(State, Base, End)) {
    return -ENOMEM;
  }

  auto FirstIt = FirstOverlappingRegion(State.Regions, Base, End);
  for (auto It = FirstIt; It != State.Regions.end() && It->first < End; ++It) {
    if (!IsWithinMaximumProtection(Protection, It->second.MaximumProtection)) {
      return -EACCES;
    }
  }

  if (FirstIt != State.Regions.end() && FirstIt->first == Base && FirstIt->second.End == End && !FirstIt->second.LazyUnbacked) {
    FirstIt->second.Protection = static_cast<uint8_t>(Protection);
    MergeRegionsAround<decltype(State.Regions), Region>(State.Regions, Base, End);
    return 0;
  }

  auto It = FirstIt;
  while (It != State.Regions.end() && It->first < End) {
    const uint64_t RegionStart = It->first;
    Region Existing = std::move(It->second);
    if (RegionStart < Base) {
      Region Left = Existing;
      Left.End = Base;
      It->second = std::move(Left);
      ++It;
    } else {
      It = State.Regions.erase(It);
    }

    const uint64_t ProtectedStart = std::max(RegionStart, Base);
    const uint64_t ProtectedEnd = std::min(Existing.End, End);
    uint64_t ProtectedHostBase = (Existing.BusError || Existing.LazyUnbacked) ? 0 : Existing.HostBase + (ProtectedStart - RegionStart);
    std::shared_ptr<void> ProtectedBackingOwner = Existing.BackingOwner;
    bool ProtectedLazyUnbacked = Existing.LazyUnbacked;
    if (Existing.LazyUnbacked && Protection != 0) {
      const uint64_t SubLen = ProtectedEnd - ProtectedStart;
      auto Backing = WasmGuestBacking::Allocate(SubLen);
      if (!Backing) {
        return -ENOMEM;
      }
      uint64_t SubHostBase = Backing->HostBase();
      if ((SubHostBase & (GuestPageSize - 1)) != 0) {
        if (SubLen > std::numeric_limits<uint64_t>::max() - (GuestPageSize - 1)) {
          return -ENOMEM;
        }
        Backing.reset();
        Backing = WasmGuestBacking::Allocate(SubLen + GuestPageSize - 1);
        if (!Backing) {
          return -ENOMEM;
        }
        const uint64_t UnalignedBase = Backing->HostBase();
        const uint64_t Offset = (GuestPageSize - (UnalignedBase & (GuestPageSize - 1))) & (GuestPageSize - 1);
        SubHostBase = UnalignedBase + Offset;
      }
      ProtectedHostBase = SubHostBase;
      ProtectedBackingOwner = std::shared_ptr<void> {Backing};
      ProtectedLazyUnbacked = false;
    }
    const uint64_t ProtectedFileOffset = Existing.FileSource ? Existing.FileOffset + (ProtectedStart - RegionStart) : 0;
    const uint64_t ProtectedImageOffset = Existing.PrivateFileState ? Existing.PrivateFileImageOffset + (ProtectedStart - RegionStart) : 0;
    const uint64_t ProtectedSharedAnonymousOffset =
      Existing.SharedAnonymousSource ? Existing.SharedAnonymousOffset + (ProtectedStart - RegionStart) : 0;
    State.Regions.emplace(ProtectedStart, Region {ProtectedEnd, ProtectedHostBase, static_cast<uint8_t>(Protection), ProtectedBackingOwner,
                                                  Existing.BusError, Existing.MaximumProtection, Existing.Shared, Existing.FileSource,
                                                  ProtectedFileOffset, Existing.PrivateFileState, ProtectedImageOffset, Existing.SharedFileChunk,
                                                  Existing.GrowDown, Existing.SharedAnonymousSource, ProtectedSharedAnonymousOffset,
                                                  Existing.WipeOnFork, Existing.DontFork, Existing.AuxiliaryReadBacking, ProtectedLazyUnbacked});

    TrimRightEdge<decltype(State.Regions), Region>(Existing, RegionStart, End, State.Regions);
  }

  MergeRegionsAround<decltype(State.Regions), Region>(State.Regions, Base, End);
  return 0;
}

void WasmGuestAddressSpace::RebuildSharedFileMappings(Snapshot& State) {
  if (State.SharedFileMappings) {
    State.SharedFileMappings->clear();
  }
  State.HasWritableAuxiliaryBackings = false;
  for (const auto& [Base, Region] : State.Regions) {
    if (!Region.Shared || Region.BusError || !Region.FileSource) {
      continue;
    }
    const uint64_t Length = Region.End - Base;
    State.MutableSharedFiles().push_back(
      {Base, Length, Region.Protection, Region.LazyUnbacked ? std::nullopt : std::optional<uint64_t> {Region.HostBase}, Region.BackingOwner,
       Region.BusError, Region.MaximumProtection, Region.Shared, Region.FileSource, Region.FileOffset, Region.PrivateFileState,
       Region.PrivateFileImageOffset, Region.SharedFileChunk, Region.GrowDown, Region.SharedAnonymousSource, Region.SharedAnonymousOffset,
       Region.WipeOnFork, Region.DontFork, Region.AuxiliaryReadBacking, Region.LazyUnbacked});
    if ((Region.Protection & Write) != 0 && Region.AuxiliaryReadBacking && Region.AuxiliaryReadBacking->IsWritable()) {
      State.HasWritableAuxiliaryBackings = true;
    }
  }
  State.HasSharedFileMappings = State.SharedFileMappings && !State.SharedFileMappings->empty();
}

template<typename Mutator>
int WasmGuestAddressSpace::Mutate(Mutator&& Mutation, uint64_t InvalidateBase, uint64_t InvalidateEnd) noexcept {
  try {
    for (;;) {
      std::shared_ptr<const Snapshot> Previous;
      {
        WasmGuestMemoryGuard Guard;
        Previous = State;
      }

      auto Updated = std::make_shared<Snapshot>(*Previous);
      const int Result = Mutation(*Updated);
      if (Result != 0) {
        return Result;
      }
      RebuildSharedFileMappings(*Updated);

      std::shared_ptr<const Snapshot> Published = std::move(Updated);
      std::shared_ptr<const Snapshot> Retired;
      {
        WasmGuestMemoryGuard Guard;
        if (State != Previous) {
          continue;
        }
        WasmGuestMemorySeqWriteScope SeqScope;
        InvalidateFlat32RangeLocked(InvalidateBase, InvalidateEnd);
        Retired = std::move(State);
        State = std::move(Published);
        PermissionsEnabledMirror.store(State->PermissionsEnabled, std::memory_order_release);
        HasSharedFileMappingsMirror.store(State->HasSharedFileMappings, std::memory_order_release);
        HasWritableAuxiliaryBackingsMirror.store(State->HasWritableAuxiliaryBackings, std::memory_order_release);
        SnapshotSeq.fetch_add(1, std::memory_order_release);
        CodeWriteGeneration.fetch_add(1, std::memory_order_acq_rel);
        GlobalGuestMemoryEpoch.fetch_add(1, std::memory_order_acq_rel);
      }
      // Retired and Previous release their map snapshots only after the guard
      // has left scope. No allocator or map destructor runs under the guard.
      return 0;
    }
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::Map(uint64_t Base, uint64_t Length, uint32_t Protection, bool Replace) noexcept {
  return MapBacking(Base, Base, Length, Protection, Replace);
}

int WasmGuestAddressSpace::MapBacking(uint64_t GuestBase, uint64_t HostBase, uint64_t Length, uint32_t Protection, bool Replace,
                                      std::shared_ptr<void> BackingOwner, uint32_t MaximumProtection, bool Shared,
                                      std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource,
                                      uint64_t SharedAnonymousOffset) noexcept {
  uint64_t End {};
  if (!IsValidPageRange(GuestBase, Length, End) || !IsValidBackingRange(HostBase, Length) || !IsValidProtection(Protection) ||
      !IsValidProtection(MaximumProtection)) {
    return -EINVAL;
  }
  if (!IsWithinMaximumProtection(Protection, MaximumProtection)) {
    return -EACCES;
  }

  return Mutate([=](Snapshot& Updated) {
    return MapSnapshot(Updated, GuestBase, End, HostBase, Protection, MaximumProtection, Replace, BackingOwner, false, Shared, {}, 0, {}, 0,
                       {}, false, SharedAnonymousSource, SharedAnonymousOffset, false, false, {}, false);
  }, GuestBase, End);
}

int WasmGuestAddressSpace::Unmap(uint64_t Base, uint64_t Length) noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End)) {
    return -EINVAL;
  }

  return Mutate([=](Snapshot& Updated) { return UnmapSnapshot(Updated, Base, End); }, Base, End);
}

int WasmGuestAddressSpace::Protect(uint64_t Base, uint64_t Length, uint32_t Protection) noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End) || !IsValidProtection(Protection)) {
    return -EINVAL;
  }

  return Mutate([=](Snapshot& Updated) { return ProtectSnapshot(Updated, Base, End, Protection); }, Base, End);
}

int WasmGuestAddressSpace::SetWipeOnFork(uint64_t Base, uint64_t Length, bool Wipe) noexcept {
  return SetForkPolicy(Base, Length, Wipe, &Region::WipeOnFork);
}

int WasmGuestAddressSpace::SetDontFork(uint64_t Base, uint64_t Length, bool Exclude) noexcept {
  return SetForkPolicy(Base, Length, Exclude, &Region::DontFork);
}

int WasmGuestAddressSpace::SetForkPolicy(uint64_t Base, uint64_t Length, bool Enabled, bool Region::*Policy) noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End)) {
    return -EINVAL;
  }

  return Mutate([=](Snapshot& Updated) {
    if (!IsFullyMapped(Updated, Base, End)) {
      return -ENOMEM;
    }
    auto It = std::prev(Updated.Regions.upper_bound(Base));
    const auto OffsetRegion = [](Region& Slice, uint64_t Offset) {
      if (!Slice.BusError && !Slice.LazyUnbacked) Slice.HostBase += Offset;
      if (Slice.FileSource) Slice.FileOffset += Offset;
      if (Slice.PrivateFileState) Slice.PrivateFileImageOffset += Offset;
      if (Slice.SharedAnonymousSource) Slice.SharedAnonymousOffset += Offset;
    };
    for (; It != Updated.Regions.end() && It->first < End; ++It) {
      const uint64_t Start = It->first;
      auto& Existing = It->second;
      if (Policy == &Region::WipeOnFork && Enabled &&
          (Existing.Shared || Existing.BusError || Existing.FileSource || Existing.AuxiliaryReadBacking)) {
        return -EINVAL;
      }
      if (Existing.*Policy == Enabled) {
        continue;
      }

      if (Start < Base) {
        Region Middle = Existing;
        OffsetRegion(Middle, Base - Start);
        Existing.End = Base;
        It = Updated.Regions.emplace(Base, std::move(Middle)).first;
      }
      auto& Middle = It->second;
      if (Middle.End > End) {
        Region Right = Middle;
        OffsetRegion(Right, End - It->first);
        Updated.Regions.emplace(End, std::move(Right));
        Middle.End = End;
      }
      Middle.*Policy = Enabled;
    }
    MergeAdjacent(Updated);
    return 0;
  });
}

int WasmGuestAddressSpace::CaptureForkWipeRanges(std::vector<ForkWipeRange>& Output) const noexcept {
  std::shared_ptr<const Snapshot> Current;
  {
    WasmGuestMemoryGuard Guard;
    Current = State;
  }
  try {
    std::vector<ForkWipeRange> Captured;
    for (const auto& [GuestBase, Region] : Current->Regions) {
      if (Region.WipeOnFork && !Region.DontFork && !Region.AuxiliaryReadBacking && !Region.LazyUnbacked) {
        Captured.push_back({GuestBase, Region.HostBase, Region.End - GuestBase});
      }
    }
    Output.swap(Captured);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::ClonePrivateCopyForBorrowedFork(std::unique_ptr<WasmGuestAddressSpace>& Out) const noexcept {
  Out.reset();
  std::vector<Mapping> ParentMappings;
  bool PermissionsEnabled {};
  const int CaptureResult = CaptureMappings(ParentMappings, &PermissionsEnabled);
  if (CaptureResult != 0) {
    return CaptureResult;
  }

  try {
    std::vector<Mapping> ChildMappings;
    ChildMappings.reserve(ParentMappings.size());
    for (const auto& Region : ParentMappings) {
      if (Region.DontFork) {
        continue;
      }
      Mapping Copy = Region;
      const bool ShouldPrivateCopy =
        !Region.Shared && !Region.LazyUnbacked && !Region.BusError && !Region.AuxiliaryReadBacking &&
        (Region.Protection & Write) != 0 && Region.Length > 0 && Region.BackingBase.has_value();
      if (ShouldPrivateCopy) {
        if (Region.Length > std::numeric_limits<std::size_t>::max()) {
          return -ENOMEM;
        }
        const std::size_t CopyLength = static_cast<std::size_t>(Region.Length);
        errno = 0;
        void* CopyPtr = ::mmap(nullptr, CopyLength, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (CopyPtr == MAP_FAILED) {
          const int Error = errno;
          return Error > 0 ? -Error : -ENOMEM;
        }
        std::shared_ptr<void> CopyOwner(CopyPtr, [CopyLength](void* Ptr) noexcept {
          if (Ptr != nullptr && Ptr != MAP_FAILED) {
            (void)::munmap(Ptr, CopyLength);
          }
        });
        if (!Region.WipeOnFork) {
          constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<std::uintptr_t>::max());
          if (*Region.BackingBase == 0 || *Region.BackingBase > MaxAddress || CopyLength > MaxAddress - *Region.BackingBase) {
            return -EFAULT;
          }
          const auto* Src = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(*Region.BackingBase));
          std::memcpy(CopyPtr, Src, CopyLength);
        }
        Copy.BackingBase = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(CopyPtr));
        Copy.BackingOwner = std::move(CopyOwner);
        Copy.FileSource.reset();
        Copy.FileOffset = 0;
        Copy.PrivateFileState.reset();
        Copy.PrivateFileImageOffset = 0;
        Copy.SharedFileChunk.reset();
        Copy.SharedAnonymousSource.reset();
        Copy.SharedAnonymousOffset = 0;
      }
      ChildMappings.push_back(std::move(Copy));
    }

    auto Child = std::make_unique<WasmGuestAddressSpace>();
    if (PermissionsEnabled || !ChildMappings.empty()) {
      PreparedMappings Prepared;
      const int PrepResult = Child->PrepareMappings(ChildMappings, Prepared);
      if (PrepResult != 0) {
        return PrepResult;
      }
      const int PubResult = Child->PublishMappings(std::move(Prepared));
      if (PubResult != 0) {
        return PubResult;
      }
    }
    Out = std::move(Child);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareForkExclusions(std::vector<ForkExcludedRange>& Output, PreparedMappings& Prepared) const noexcept {
  std::shared_ptr<const Snapshot> Current;
  {
    WasmGuestMemoryGuard Guard;
    Current = State;
  }
  // Keep the immutable parent snapshot pinned while performing auxiliary
  // reads below, after the guest-memory guard has been released.
  try {
    std::vector<ForkExcludedRange> Excluded;
    uint64_t TotalAuxiliaryLength {};
    for (const auto& [Base, Region] : Current->Regions) {
      if (Region.DontFork) {
        Excluded.push_back({Base, Region.End - Base});
      } else if (Region.AuxiliaryReadBacking) {
        if (Region.AuxiliaryReadBacking->IsWritable()) {
          return -EOPNOTSUPP;
        }
        if (Region.End < Base) {
          return -EINVAL;
        }
        const uint64_t Length = Region.End - Base;
        if (Length == 0 || (Base & (GuestPageSize - 1)) != 0 || (Length & (GuestPageSize - 1)) != 0) {
          return -EINVAL;
        }
        if (!Region.AuxiliaryReadBacking->Contains(Region.HostBase, Length)) {
          return -EFAULT;
        }
        if (Length > std::numeric_limits<uint64_t>::max() - TotalAuxiliaryLength) {
          return -EOVERFLOW;
        }
        TotalAuxiliaryLength += Length;
      }
    }
    PreparedMappings Candidate;
    if (!Excluded.empty() || TotalAuxiliaryLength != 0) {
      auto Child = std::make_shared<Snapshot>(*Current);
      for (const auto& Range : Excluded) {
        Child->Regions.erase(Range.Base);
      }

      std::shared_ptr<WasmGuestBacking> AuxiliaryCopy;
      uint64_t CopyHostBase {};
      if (TotalAuxiliaryLength != 0) {
        if (TotalAuxiliaryLength > std::numeric_limits<std::size_t>::max()) {
          return -ENOMEM;
        }
        errno = 0;
        AuxiliaryCopy = WasmGuestBacking::Allocate(TotalAuxiliaryLength);
        if (!AuxiliaryCopy) {
          const int Error = errno;
          return Error > 0 ? -Error : -ENOMEM;
        }
        CopyHostBase = AuxiliaryCopy->HostBase();
        const uint64_t MaximumAddress = std::numeric_limits<std::uintptr_t>::max();
        if (TotalAuxiliaryLength > AuxiliaryCopy->Length() || CopyHostBase > MaximumAddress ||
            TotalAuxiliaryLength > MaximumAddress - CopyHostBase) {
          return -EOVERFLOW;
        }
      }

      uint64_t Cursor {};
      // Snapshot regions are ordered by guest address; page-sized lengths
      // keep each copied range disjoint and guest-page aligned.
      for (const auto& [Base, Region] : Current->Regions) {
        if (Region.DontFork || !Region.AuxiliaryReadBacking) {
          continue;
        }

        const uint64_t Length = Region.End - Base;
        if ((Cursor & (GuestPageSize - 1)) != 0 || Cursor > TotalAuxiliaryLength || Length > TotalAuxiliaryLength - Cursor) {
          return -EOVERFLOW;
        }

        const uint64_t HostBase = CopyHostBase + Cursor;
        auto* Destination = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(HostBase));
        const int ReadResult = Region.AuxiliaryReadBacking->Read(
          Region.HostBase, std::span<std::byte> {Destination, static_cast<std::size_t>(Length)});
        if (ReadResult != 0) {
          return ReadResult < 0 ? ReadResult : -EIO;
        }

        auto ChildRegion = Child->Regions.find(Base);
        if (ChildRegion == Child->Regions.end()) {
          return -EINVAL;
        }
        ChildRegion->second.HostBase = HostBase;
        ChildRegion->second.BackingOwner = AuxiliaryCopy;
        ChildRegion->second.AuxiliaryReadBacking.reset();
        Cursor += Length;
      }
      if (Cursor != TotalAuxiliaryLength) {
        return -EINVAL;
      }

      RebuildSharedFileMappings(*Child);
      Candidate.Owner = this;
      Candidate.OwnerIdentity = Identity;
      Candidate.State = std::move(Child);
    }
    Output.swap(Excluded);
    Prepared = std::move(Candidate);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareMappings(std::span<const Mapping> Mappings, PreparedMappings& Prepared) const noexcept {
  return PrepareOverlayMappings(Mappings, std::span<const Mapping> {}, Prepared);
}

int WasmGuestAddressSpace::PrepareOverlayMappings(std::span<const Mapping> BaseMappings, std::span<const Mapping> Overlays,
                                                  PreparedMappings& Prepared) const noexcept {
  try {
    uint64_t PreviousEnd {};
    bool HasPrevious = false;

    for (const Mapping& Mapping : BaseMappings) {
      uint64_t End {};
      const uint64_t HostBase = Mapping.LazyUnbacked ? 0 : Mapping.BackingBase.value_or(Mapping.Base);
      if (!IsValidPageRange(Mapping.Base, Mapping.Length, End) || !IsValidBackingRange(HostBase, Mapping.Length) ||
          !IsValidProtection(Mapping.Protection) || !IsValidProtection(Mapping.MaximumProtection) ||
          (Mapping.LazyUnbacked &&
           (Mapping.Protection != 0 || Mapping.Shared || Mapping.BusError || Mapping.FileSource || Mapping.BackingOwner ||
            Mapping.AuxiliaryReadBacking || Mapping.BackingBase.value_or(0) != 0)) ||
          !IsValidFileRange(Mapping.FileSource, Mapping.FileOffset, Mapping.Length) ||
          !IsValidPrivateFileImage(Mapping.FileSource, Mapping.Shared, Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.Length) ||
          !IsValidSharedFileChunk(Mapping.SharedFileChunk, Mapping.BackingOwner, Mapping.Shared, Mapping.BusError, Mapping.FileSource) ||
          !IsValidSharedAnonymousRange(Mapping.SharedAnonymousSource, Mapping.BackingOwner, HostBase, Mapping.Length, Mapping.Shared,
                                       Mapping.BusError, Mapping.GrowDown, Mapping.FileSource, Mapping.PrivateFileState,
                                       Mapping.SharedFileChunk, Mapping.SharedAnonymousOffset) ||
          !IsValidAuxiliaryMapping(Mapping.AuxiliaryReadBacking, Mapping.BackingBase.has_value(), HostBase, Mapping.Length,
                                      Mapping.Protection, Mapping.MaximumProtection, Mapping.Shared, Mapping.BackingOwner, Mapping.BusError,
                                      Mapping.PrivateFileState, Mapping.SharedFileChunk, Mapping.GrowDown,
                                      Mapping.SharedAnonymousSource, Mapping.WipeOnFork)) {
        return -EINVAL;
      }
      if (!IsWithinMaximumProtection(Mapping.Protection, Mapping.MaximumProtection)) {
        return -EACCES;
      }
      if (Mapping.WipeOnFork && (Mapping.Shared || Mapping.BusError || Mapping.FileSource || Mapping.AuxiliaryReadBacking)) {
        return -EINVAL;
      }
      if (Mapping.GrowDown && (Mapping.Shared || Mapping.BusError || Mapping.FileSource || !Mapping.BackingOwner)) {
        return -EINVAL;
      }
      if (HasPrevious && Mapping.Base < PreviousEnd) {
        return -EINVAL;
      }
      PreviousEnd = End;
      HasPrevious = true;
    }

    // Overlays may replace one another, but every range is validated before
    // constructing the candidate snapshot or touching the caller's Prepared.
    for (const Mapping& Mapping : Overlays) {
      uint64_t End {};
      const uint64_t HostBase = Mapping.BackingBase.value_or(Mapping.Base);
      if (!IsValidPageRange(Mapping.Base, Mapping.Length, End) || !IsValidBackingRange(HostBase, Mapping.Length) ||
          !IsValidProtection(Mapping.Protection) || !IsValidProtection(Mapping.MaximumProtection) ||
          !IsValidFileRange(Mapping.FileSource, Mapping.FileOffset, Mapping.Length) ||
          !IsValidPrivateFileImage(Mapping.FileSource, Mapping.Shared, Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.Length) ||
          !IsValidSharedFileChunk(Mapping.SharedFileChunk, Mapping.BackingOwner, Mapping.Shared, Mapping.BusError, Mapping.FileSource) ||
          !IsValidSharedAnonymousRange(Mapping.SharedAnonymousSource, Mapping.BackingOwner, HostBase, Mapping.Length, Mapping.Shared,
                                       Mapping.BusError, Mapping.GrowDown, Mapping.FileSource, Mapping.PrivateFileState,
                                       Mapping.SharedFileChunk, Mapping.SharedAnonymousOffset) ||
          !IsValidAuxiliaryMapping(Mapping.AuxiliaryReadBacking, Mapping.BackingBase.has_value(), HostBase, Mapping.Length,
                                      Mapping.Protection, Mapping.MaximumProtection, Mapping.Shared, Mapping.BackingOwner, Mapping.BusError,
                                      Mapping.PrivateFileState, Mapping.SharedFileChunk, Mapping.GrowDown,
                                      Mapping.SharedAnonymousSource, Mapping.WipeOnFork)) {
        return -EINVAL;
      }
      if (!IsWithinMaximumProtection(Mapping.Protection, Mapping.MaximumProtection)) {
        return -EACCES;
      }
      if (Mapping.GrowDown && (Mapping.Shared || Mapping.BusError || Mapping.FileSource || !Mapping.BackingOwner)) {
        return -EINVAL;
      }
    }

    auto Updated = std::make_shared<Snapshot>();
    Updated->PermissionsEnabled = true;
    for (const Mapping& Mapping : BaseMappings) {
      if (Mapping.Shared && !Mapping.BusError && Mapping.FileSource) {
        Updated->HasSharedFileMappings = true;
      }
      const uint64_t End = Mapping.Base + Mapping.Length;
      const uint64_t HostBase = Mapping.LazyUnbacked ? 0 : Mapping.BackingBase.value_or(Mapping.Base);
      const auto Previous = Updated->Regions.rbegin();
      const uint64_t PreviousHostEnd =
        Previous == Updated->Regions.rend() ? 0 : Previous->second.HostBase + (Previous->second.End - Previous->first);
      if (Previous != Updated->Regions.rend() && Previous->second.End == Mapping.Base && Previous->second.Protection == Mapping.Protection &&
          Previous->second.MaximumProtection == Mapping.MaximumProtection && Previous->second.BusError == Mapping.BusError &&
          Previous->second.WipeOnFork == Mapping.WipeOnFork &&
          Previous->second.DontFork == Mapping.DontFork &&
          Previous->second.Shared == Mapping.Shared && Previous->second.GrowDown == Mapping.GrowDown &&
          Previous->second.LazyUnbacked == Mapping.LazyUnbacked &&
          CanMergeSharedAnonymousRanges(Previous->second, Updated->Regions.rbegin()->first, Mapping) &&
          CanMergeFileRanges(Previous->second, Updated->Regions.rbegin()->first, Mapping) &&
          CanMergePrivateFileState(Previous->second, Previous->second.End - Updated->Regions.rbegin()->first, Mapping) &&
          SameAuxiliaryReadBacking(Previous->second.AuxiliaryReadBacking, Mapping.AuxiliaryReadBacking) &&
          SameSharedFileChunk(Previous->second.SharedFileChunk, Mapping.SharedFileChunk) &&
          (Previous->second.LazyUnbacked || PreviousHostEnd == HostBase) &&
          SameOwner(Previous->second.BackingOwner, Mapping.BackingOwner)) {
        Updated->Regions.rbegin()->second.End = End;
      } else {
        Updated->Regions.emplace(Mapping.Base,
                                 Region {End, HostBase, static_cast<uint8_t>(Mapping.Protection), Mapping.BackingOwner, Mapping.BusError,
                                         Mapping.MaximumProtection, Mapping.Shared, Mapping.FileSource, Mapping.FileOffset,
                                         Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.SharedFileChunk, Mapping.GrowDown,
                                         Mapping.SharedAnonymousSource, Mapping.SharedAnonymousOffset, Mapping.WipeOnFork, Mapping.DontFork,
                                         Mapping.AuxiliaryReadBacking, Mapping.LazyUnbacked});
      }
    }

    for (const Mapping& Mapping : Overlays) {
      const uint64_t End = Mapping.Base + Mapping.Length;
      const uint64_t HostBase = Mapping.LazyUnbacked ? 0 : Mapping.BackingBase.value_or(Mapping.Base);
      const int OverlayResult = MapSnapshot(*Updated, Mapping.Base, End, HostBase, Mapping.Protection, Mapping.MaximumProtection, true,
                                            Mapping.BackingOwner, Mapping.BusError, Mapping.Shared, Mapping.FileSource, Mapping.FileOffset,
                                            Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.SharedFileChunk, Mapping.GrowDown,
                                            Mapping.SharedAnonymousSource, Mapping.SharedAnonymousOffset, Mapping.WipeOnFork, Mapping.DontFork,
                                            Mapping.AuxiliaryReadBacking, Mapping.BackingBase.has_value(), Mapping.LazyUnbacked);
      if (OverlayResult != 0) {
        return OverlayResult;
      }
    }

    RebuildSharedFileMappings(*Updated);

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareCurrentOverlays(std::span<const Mapping> Overlays, bool EnablePermissions,
                                                 PreparedMappings& Prepared) const noexcept {
  return PrepareCurrentOverlaysInternal(Overlays, EnablePermissions, Prepared, false, 0, 0, 0, 0);
}

int WasmGuestAddressSpace::PrepareCurrentFileGrowthOverlays(std::span<const Mapping> Overlays, uint64_t Device, uint64_t Inode,
                                                            uint64_t OldRoundedEOF, uint64_t MaximumRoundedEOF,
                                                            PreparedMappings& Prepared) const noexcept {
  if (OldRoundedEOF > MaximumRoundedEOF || (OldRoundedEOF & (GuestPageSize - 1)) != 0 ||
      (MaximumRoundedEOF & (GuestPageSize - 1)) != 0) {
    return -EINVAL;
  }
  return PrepareCurrentOverlaysInternal(Overlays, false, Prepared, true, Device, Inode, OldRoundedEOF, MaximumRoundedEOF);
}

int WasmGuestAddressSpace::PrepareCurrentOverlaysInternal(std::span<const Mapping> Overlays, bool EnablePermissions,
                                                          PreparedMappings& Prepared, bool FileGrowth, uint64_t Device,
                                                          uint64_t Inode, uint64_t OldRoundedEOF,
                                                          uint64_t MaximumRoundedEOF) const noexcept {
  std::shared_ptr<const Snapshot> Previous;
  {
    WasmGuestMemoryGuard Guard;
    Previous = State;
  }

  try {
    for (const Mapping& Mapping : Overlays) {
      uint64_t End {};
      const uint64_t HostBase = Mapping.BackingBase.value_or(Mapping.Base);
      if (!IsValidPageRange(Mapping.Base, Mapping.Length, End) || !IsValidBackingRange(HostBase, Mapping.Length) ||
          !IsValidProtection(Mapping.Protection) || !IsValidProtection(Mapping.MaximumProtection) ||
          !IsValidFileRange(Mapping.FileSource, Mapping.FileOffset, Mapping.Length) ||
          !IsValidPrivateFileImage(Mapping.FileSource, Mapping.Shared, Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.Length) ||
          !IsValidSharedFileChunk(Mapping.SharedFileChunk, Mapping.BackingOwner, Mapping.Shared, Mapping.BusError, Mapping.FileSource) ||
          !IsValidSharedAnonymousRange(Mapping.SharedAnonymousSource, Mapping.BackingOwner, HostBase, Mapping.Length, Mapping.Shared,
                                       Mapping.BusError, Mapping.GrowDown, Mapping.FileSource, Mapping.PrivateFileState,
                                       Mapping.SharedFileChunk, Mapping.SharedAnonymousOffset) ||
          !IsValidAuxiliaryMapping(Mapping.AuxiliaryReadBacking, Mapping.BackingBase.has_value(), HostBase, Mapping.Length,
                                      Mapping.Protection, Mapping.MaximumProtection, Mapping.Shared, Mapping.BackingOwner, Mapping.BusError,
                                      Mapping.PrivateFileState, Mapping.SharedFileChunk, Mapping.GrowDown,
                                      Mapping.SharedAnonymousSource, Mapping.WipeOnFork)) {
        return -EINVAL;
      }
      if (!IsWithinMaximumProtection(Mapping.Protection, Mapping.MaximumProtection)) {
        return -EACCES;
      }
      if (Mapping.GrowDown && (Mapping.Shared || Mapping.BusError || Mapping.FileSource || (!Mapping.BackingOwner && !Mapping.LazyUnbacked))) {
        return -EINVAL;
      }
    }

    auto Updated = std::make_shared<Snapshot>(*Previous);
    Updated->PermissionsEnabled = Previous->PermissionsEnabled || EnablePermissions;
    for (const Mapping& Mapping : Overlays) {
      const uint64_t End = Mapping.Base + Mapping.Length;
      const uint64_t HostBase = Mapping.LazyUnbacked ? 0 : Mapping.BackingBase.value_or(Mapping.Base);
      const int OverlayResult = MapSnapshot(*Updated, Mapping.Base, End, HostBase, Mapping.Protection, Mapping.MaximumProtection, true,
                                            Mapping.BackingOwner, Mapping.BusError, Mapping.Shared, Mapping.FileSource, Mapping.FileOffset,
                                            Mapping.PrivateFileState, Mapping.PrivateFileImageOffset, Mapping.SharedFileChunk, Mapping.GrowDown,
                                            Mapping.SharedAnonymousSource, Mapping.SharedAnonymousOffset, Mapping.WipeOnFork, Mapping.DontFork,
                                            Mapping.AuxiliaryReadBacking, Mapping.BackingBase.has_value(), Mapping.LazyUnbacked);
      if (OverlayResult != 0) {
        return OverlayResult;
      }
    }

    std::shared_ptr<PreparedGrowthStorage> GrowthStorage;
    if (FileGrowth) {
      GrowthStorage = std::make_shared<PreparedGrowthStorage>();
      GrowthStorage->OriginalState = Previous;
      GrowthStorage->Device = Device;
      GrowthStorage->Inode = Inode;
      GrowthStorage->OldRoundedEOF = OldRoundedEOF;
      GrowthStorage->MaximumRoundedEOF = MaximumRoundedEOF;

      std::size_t CandidateRegions {};
      for (const auto& [RegionBase, Region] : Previous->Regions) {
        const uint64_t RegionLength = Region.End - RegionBase;
        if (!Region.BusError || !Region.FileSource || !Region.FileSource->IsRegularFile() ||
            Region.FileSource->GetDevice() != Device || Region.FileSource->GetInode() != Inode ||
            RegionLength > std::numeric_limits<uint64_t>::max() - Region.FileOffset) {
          continue;
        }
        const uint64_t FileEnd = Region.FileOffset + RegionLength;
        if (Region.FileOffset >= MaximumRoundedEOF || FileEnd <= OldRoundedEOF) {
          continue;
        }
        if (CandidateRegions == std::numeric_limits<std::size_t>::max()) {
          return -ENOMEM;
        }
        ++CandidateRegions;
      }
      if (CandidateRegions > std::numeric_limits<std::size_t>::max() / 2) {
        return -ENOMEM;
      }

      // At most one variable actual-EOF split and one defensive overlay-end
      // split can be needed per original BusError region, regardless of how
      // many guest pages the requested write spans.
      const std::size_t SpareCount = CandidateRegions * 2;
      GrowthStorage->SpareNodes.reserve(SpareCount);
      if (Updated->Regions.size() > std::numeric_limits<std::size_t>::max() - SpareCount) {
        return -ENOMEM;
      }
      GrowthStorage->RetiredOwners.reserve(Updated->Regions.size() + SpareCount);
      Updated->MutableSharedFiles().reserve(Updated->Regions.size() + SpareCount);

      std::map<uint64_t, Region> SpareMap;
      for (std::size_t Index = 0; Index < SpareCount; ++Index) {
        auto NodeIt = SpareMap.emplace(static_cast<uint64_t>(Index), Region {}).first;
        GrowthStorage->SpareNodes.push_back(SpareMap.extract(NodeIt));
      }
    }
    RebuildSharedFileMappings(*Updated);

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    NewPrepared.GrowthStorage = std::move(GrowthStorage);
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

void WasmGuestAddressSpace::FinalizePreparedFileGrowth(PreparedMappings& Prepared, uint64_t ActualRoundedEOF,
                                                       const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  auto Growth = Prepared.GrowthStorage;
  if (Prepared.Owner != this || Prepared.OwnerIdentity != Identity || !Prepared.State || !Growth || !Growth->OriginalState ||
      ActualRoundedEOF < Growth->OldRoundedEOF || ActualRoundedEOF > Growth->MaximumRoundedEOF) {
    std::abort();
  }

  auto& Regions = Prepared.State->Regions;
  auto SplitAt = [&](uint64_t Address) noexcept {
    auto RightIt = Regions.lower_bound(Address);
    if (RightIt != Regions.end() && RightIt->first == Address) {
      return;
    }
    if (RightIt == Regions.begin()) {
      std::abort();
    }
    auto LeftIt = std::prev(RightIt);
    if (Address == LeftIt->second.End) {
      return;
    }
    if (Address <= LeftIt->first || Address >= LeftIt->second.End) {
      std::abort();
    }
    if (Growth->SpareNodes.empty()) {
      std::abort();
    }

    auto Node = std::move(Growth->SpareNodes.back());
    Growth->SpareNodes.pop_back();
    Region Right = LeftIt->second;
    const uint64_t Delta = Address - LeftIt->first;
    if (!Right.BusError) {
      Right.HostBase += Delta;
    }
    if (Right.FileSource) {
      Right.FileOffset += Delta;
    }
    if (Right.PrivateFileState) {
      Right.PrivateFileImageOffset += Delta;
    }
    if (Right.SharedAnonymousSource) {
      Right.SharedAnonymousOffset += Delta;
    }
    LeftIt->second.End = Address;
    Node.key() = Address;
    Node.mapped() = std::move(Right);
    const auto InsertResult = Regions.insert(std::move(Node));
    if (!InsertResult.inserted) {
      std::abort();
    }
  };

  for (const auto& [OriginalBase, Original] : Growth->OriginalState->Regions) {
    if (!Original.BusError || !Original.FileSource || !Original.FileSource->IsRegularFile() ||
        Original.FileSource->GetDevice() != Growth->Device || Original.FileSource->GetInode() != Growth->Inode) {
      continue;
    }
    const uint64_t OriginalLength = Original.End - OriginalBase;
    if (OriginalLength > std::numeric_limits<uint64_t>::max() - Original.FileOffset) {
      std::abort();
    }
    const uint64_t FileEnd = Original.FileOffset + OriginalLength;
    const uint64_t OverlayFileBegin = std::max(Original.FileOffset, Growth->OldRoundedEOF);
    const uint64_t OverlayFileEnd = std::min(FileEnd, Growth->MaximumRoundedEOF);
    const uint64_t RestoreFileBegin = std::max(OverlayFileBegin, ActualRoundedEOF);
    if (RestoreFileBegin >= OverlayFileEnd) {
      continue;
    }

    const uint64_t GuestBegin = OriginalBase + (RestoreFileBegin - Original.FileOffset);
    const uint64_t GuestEnd = OriginalBase + (OverlayFileEnd - Original.FileOffset);
    SplitAt(GuestBegin);
    SplitAt(GuestEnd);

    auto It = Regions.lower_bound(GuestBegin);
    uint64_t Cursor = GuestBegin;
    while (It != Regions.end() && It->first < GuestEnd) {
      if (It->first != Cursor || It->second.End > GuestEnd) {
        std::abort();
      }
      if (It->second.BackingOwner) {
        if (Growth->RetiredOwners.size() == Growth->RetiredOwners.capacity()) {
          std::abort();
        }
        Growth->RetiredOwners.push_back(It->second.BackingOwner);
      }
      if (It->second.AuxiliaryReadBacking) {
        if (Growth->RetiredOwners.size() == Growth->RetiredOwners.capacity()) {
          std::abort();
        }
        Growth->RetiredOwners.push_back(It->second.AuxiliaryReadBacking);
      }

      Region Restored = Original;
      const uint64_t Delta = It->first - OriginalBase;
      Restored.End = It->second.End;
      if (!Restored.BusError) {
        Restored.HostBase += Delta;
      }
      if (Restored.FileSource) {
        Restored.FileOffset += Delta;
      }
      if (Restored.PrivateFileState) {
        Restored.PrivateFileImageOffset += Delta;
      }
      if (Restored.SharedAnonymousSource) {
        Restored.SharedAnonymousOffset += Delta;
      }
      It->second = std::move(Restored);
      Cursor = It->second.End;
      ++It;
    }
    if (Cursor != GuestEnd) {
      std::abort();
    }
  }
  RebuildSharedFileMappings(*Prepared.State);
}

int WasmGuestAddressSpace::CaptureMappingsImpl(std::vector<Mapping>& Output, bool* PermissionsEnabled, bool SharedFilesOnly) const noexcept {
  std::shared_ptr<const Snapshot> Current;
  bool CapturedPermissionsEnabled {};
  {
    WasmGuestMemoryReadGuard Guard;
    Current = State;
    CapturedPermissionsEnabled = Current->PermissionsEnabled;
  }

  try {
    if (SharedFilesOnly) {
      if (!Current->HasSharedFileMappings) {
        Output.clear();
      } else {
        Output = *Current->SharedFileMappings;
      }
      if (PermissionsEnabled != nullptr) {
        *PermissionsEnabled = CapturedPermissionsEnabled;
      }
      return 0;
    }
    std::vector<Mapping> Captured;
    Captured.reserve(Current->Regions.size());
    for (const auto& [Base, Region] : Current->Regions) {
      const uint64_t Length = Region.End - Base;
      Captured.push_back(
        {Base, Length, Region.Protection, Region.LazyUnbacked ? std::nullopt : std::optional<uint64_t> {Region.HostBase}, Region.BackingOwner,
         Region.BusError, Region.MaximumProtection, Region.Shared, Region.FileSource, Region.FileOffset, Region.PrivateFileState,
         Region.PrivateFileImageOffset, Region.SharedFileChunk, Region.GrowDown, Region.SharedAnonymousSource, Region.SharedAnonymousOffset,
         Region.WipeOnFork, Region.DontFork, Region.AuxiliaryReadBacking, Region.LazyUnbacked});
    }
    Output.swap(Captured);
    if (PermissionsEnabled != nullptr) {
      *PermissionsEnabled = CapturedPermissionsEnabled;
    }
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::CaptureMappings(std::vector<Mapping>& Output, bool* PermissionsEnabled) const noexcept {
  return CaptureMappingsImpl(Output, PermissionsEnabled, false);
}

int WasmGuestAddressSpace::CaptureSharedFileMappings(std::vector<Mapping>& Output, bool* PermissionsEnabled) const noexcept {
  return CaptureMappingsImpl(Output, PermissionsEnabled, true);
}

void WasmGuestAddressSpace::PlanProtectRange(uint64_t Base, uint64_t RequestedEnd, uint32_t NormalizedProtection,
                                             uint64_t& OutProtectLength, int& OutRangeResult,
                                             bool& OutPermissionsEnabled) const noexcept {
  WasmGuestMemoryReadGuard Guard;
  const auto Current = State;
  OutPermissionsEnabled = Current->PermissionsEnabled;
  if (!OutPermissionsEnabled) {
    OutProtectLength = 0;
    OutRangeResult = 0;
    return;
  }

  uint64_t Cursor = Base;
  OutRangeResult = 0;
  auto It = Current->Regions.upper_bound(Base);
  if (It != Current->Regions.begin()) {
    --It;
  }
  for (; It != Current->Regions.end(); ++It) {
    const uint64_t RegionBase = It->first;
    const uint64_t RegionEnd = It->second.End;
    if (RegionEnd <= Cursor) {
      continue;
    }
    if (RegionBase > Cursor) {
      break;
    }
    if ((NormalizedProtection & ~It->second.MaximumProtection) != 0) {
      OutRangeResult = -EACCES;
      break;
    }
    Cursor = std::min(RequestedEnd, RegionEnd);
    if (Cursor == RequestedEnd) {
      break;
    }
  }
  if (Cursor != RequestedEnd && OutRangeResult == 0) {
    OutRangeResult = -ENOMEM;
  }
  OutProtectLength = Cursor - Base;
}

std::shared_ptr<const std::vector<WasmGuestAddressSpace::Mapping>> WasmGuestAddressSpace::AcquireSharedFileMappings() const noexcept {
  WasmGuestMemoryReadGuard Guard;
  return State->HasSharedFileMappings ? State->SharedFileMappings : nullptr;
}

int WasmGuestAddressSpace::PrepareProtect(uint64_t Base, uint64_t Length, uint32_t Protection, PreparedMappings& Prepared) const noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End) || !IsValidProtection(Protection)) {
    return -EINVAL;
  }

  try {
    std::shared_ptr<const Snapshot> Previous;
    {
      WasmGuestMemoryGuard Guard;
      Previous = State;
    }
    if (!Previous->PermissionsEnabled) {
      return -EOPNOTSUPP;
    }

    auto Updated = std::make_shared<Snapshot>(*Previous);
    const int ProtectResult = ProtectSnapshot(*Updated, Base, End, Protection);
    if (ProtectResult != 0) {
      return ProtectResult;
    }
    if (Previous->HasSharedFileMappings || Previous->HasWritableAuxiliaryBackings) {
      RebuildSharedFileMappings(*Updated);
    }

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    NewPrepared.InvalidateBase = Base;
    NewPrepared.InvalidateEnd = End;
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareBootstrapProtect(uint64_t Base, uint64_t Length, uint32_t Protection,
                                                   PreparedMappings& Prepared) const noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End) || !IsValidProtection(Protection)) {
    return -EINVAL;
  }

  try {
    std::shared_ptr<const Snapshot> Previous;
    {
      WasmGuestMemoryGuard Guard;
      Previous = State;
    }
    if (Previous->PermissionsEnabled) {
      return -EOPNOTSUPP;
    }

    auto Updated = std::make_shared<Snapshot>(*Previous);
    const int ProtectResult = ProtectSnapshot(*Updated, Base, End, Protection);
    if (ProtectResult != 0) {
      return ProtectResult;
    }
    if (Previous->HasSharedFileMappings || Previous->HasWritableAuxiliaryBackings) {
      RebuildSharedFileMappings(*Updated);
    }

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    NewPrepared.InvalidateBase = Base;
    NewPrepared.InvalidateEnd = End;
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareMapBacking(uint64_t GuestBase, uint64_t HostBase, uint64_t Length, uint32_t Protection, bool Replace,
                                             PreparedMappings& Prepared, std::shared_ptr<void> BackingOwner, uint32_t MaximumProtection,
                                             bool Shared, bool GrowDown,
                                             std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource,
                                             uint64_t SharedAnonymousOffset, bool WipeOnFork, bool DontFork, bool LazyUnbacked) const noexcept {
  uint64_t End {};
  if (!IsValidPageRange(GuestBase, Length, End) || !IsValidBackingRange(HostBase, Length) || !IsValidProtection(Protection) ||
      !IsValidProtection(MaximumProtection)) {
    return -EINVAL;
  }
  if (!IsWithinMaximumProtection(Protection, MaximumProtection)) {
    return -EACCES;
  }

  try {
    std::shared_ptr<const Snapshot> Previous;
    {
      WasmGuestMemoryGuard Guard;
      Previous = State;
    }

    if (!Replace && HasRegionOverlap(Previous->Regions, GuestBase, End)) {
      return -EEXIST;
    }

    auto Updated = std::make_shared<Snapshot>(*Previous);
    const int MapResult =
      MapSnapshot(*Updated, GuestBase, End, HostBase, Protection, MaximumProtection, Replace, BackingOwner, false, Shared, {}, 0, {}, 0, {},
                  GrowDown, SharedAnonymousSource, SharedAnonymousOffset, WipeOnFork, DontFork, {}, false, LazyUnbacked);
    if (MapResult != 0) {
      return MapResult;
    }
    if (Shared || Previous->HasSharedFileMappings || Previous->HasWritableAuxiliaryBackings) {
      RebuildSharedFileMappings(*Updated);
    }

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    NewPrepared.InvalidateBase = GuestBase;
    NewPrepared.InvalidateEnd = End;
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PrepareUnmap(uint64_t Base, uint64_t Length, PreparedMappings& Prepared) const noexcept {
  uint64_t End {};
  if (!IsValidPageRange(Base, Length, End)) {
    return -EINVAL;
  }

  try {
    std::shared_ptr<const Snapshot> Previous;
    {
      WasmGuestMemoryGuard Guard;
      Previous = State;
    }

    if (!HasRegionOverlap(Previous->Regions, Base, End)) {
      PreparedMappings NewPrepared;
      NewPrepared.Owner = this;
      NewPrepared.OwnerIdentity = Identity;
      NewPrepared.State = std::const_pointer_cast<Snapshot>(std::move(Previous));
      NewPrepared.InvalidateBase = Base;
      NewPrepared.InvalidateEnd = Base;
      Prepared = std::move(NewPrepared);
      return 0;
    }

    auto Updated = std::make_shared<Snapshot>(*Previous);
    const int UnmapResult = UnmapSnapshot(*Updated, Base, End);
    if (UnmapResult != 0) {
      return UnmapResult;
    }
    if (Previous->HasSharedFileMappings || Previous->HasWritableAuxiliaryBackings) {
      RebuildSharedFileMappings(*Updated);
    }

    PreparedMappings NewPrepared;
    NewPrepared.Owner = this;
    NewPrepared.OwnerIdentity = Identity;
    NewPrepared.State = std::move(Updated);
    NewPrepared.InvalidateBase = Base;
    NewPrepared.InvalidateEnd = End;
    Prepared = std::move(NewPrepared);
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WasmGuestAddressSpace::PublishMappings(PreparedMappings&& Prepared) noexcept {
  std::shared_ptr<const void> RetiredSnapshot;
  int Result {};
  {
    WasmGuestMemoryGuard Guard;
    Result = PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, Guard);
  }
  return Result;
}

int WasmGuestAddressSpace::PublishMappingsLocked(PreparedMappings&& Prepared, std::shared_ptr<const void>& RetiredSnapshot,
                                                 const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  if (Prepared.Owner != this || Prepared.OwnerIdentity != Identity || !Prepared.State) {
    return -EINVAL;
  }
  if (RetiredSnapshot) {
    return -EINVAL;
  }

  const uint64_t InvBase = Prepared.InvalidateBase;
  const uint64_t InvEnd = Prepared.InvalidateEnd;
  std::shared_ptr<const Snapshot> Published = std::move(Prepared.State);
  Prepared.Owner = nullptr;
  Prepared.OwnerIdentity = 0;
  auto RangeTouchesExecutable = [](const Snapshot& Snap, uint64_t Base, uint64_t End) noexcept -> bool {
    if (Base >= End || !Snap.PermissionsEnabled) {
      return true;
    }
    const auto& Regions = Snap.Regions;
    auto It = Regions.upper_bound(Base);
    if (It != Regions.begin()) {
      auto Prev = std::prev(It);
      if (Prev->second.End > Base) {
        It = Prev;
      }
    }
    for (; It != Regions.end() && It->first < End; ++It) {
      if ((It->second.Protection & Execute) != 0) {
        return true;
      }
    }
    return false;
  };
  auto NeedsCacheInvalidation = [](const Snapshot& Old, const Snapshot& New, uint64_t Base, uint64_t End) noexcept -> bool {
    if (Base >= End) {
      return false;
    }
    if ((Base == 0 && End == std::numeric_limits<uint64_t>::max()) || Old.PermissionsEnabled != New.PermissionsEnabled) {
      return true;
    }
    auto OldIt = FirstOverlappingRegion(Old.Regions, Base, End);
    if (OldIt == Old.Regions.end()) {
      return false;
    }
    for (; OldIt != Old.Regions.end() && OldIt->first < End; ++OldIt) {
      const uint64_t SubStart = std::max(OldIt->first, Base);
      const uint64_t SubEnd = std::min(OldIt->second.End, End);
      if (OldIt->second.BusError || OldIt->second.LazyUnbacked) {
        continue;
      }
      uint64_t Cursor = SubStart;
      auto NewIt = FirstOverlappingRegion(New.Regions, SubStart, SubEnd);
      while (Cursor < SubEnd) {
        if (NewIt == New.Regions.end() || NewIt->first > Cursor || NewIt->second.End <= Cursor) {
          return true;
        }
        const auto& NR = NewIt->second;
        // Write-tracking state transitions (e.g. attaching COW PrivateFileState,
        // SharedFileChunk, or AuxiliaryReadBacking at the same HostBase) must
        // invalidate cached unrestricted FlatWritePages/TLB entries.
        if (NR.BusError || NR.LazyUnbacked || NR.Shared != OldIt->second.Shared ||
            NR.PrivateFileState.get() != OldIt->second.PrivateFileState.get() ||
            NR.SharedFileChunk.get() != OldIt->second.SharedFileChunk.get() ||
            NR.AuxiliaryReadBacking.get() != OldIt->second.AuxiliaryReadBacking.get() ||
            (OldIt->second.Protection & NR.Protection) != OldIt->second.Protection) {
          return true;
        }
        const uint64_t ExpectedHost = OldIt->second.HostBase + (Cursor - OldIt->first);
        const uint64_t NewHost = NR.HostBase + (Cursor - NewIt->first);
        if (ExpectedHost != NewHost) {
          return true;
        }
        Cursor = std::min(SubEnd, NR.End);
        ++NewIt;
      }
    }
    return false;
  };
  const bool TouchesCode = (InvBase == 0 && InvEnd == std::numeric_limits<uint64_t>::max()) ||
                           RangeTouchesExecutable(*State, InvBase, InvEnd) ||
                           RangeTouchesExecutable(*Published, InvBase, InvEnd) ||
                           (InvEnd > InvBase && HasTrackedCodePageInRangeLocked(InvBase, InvEnd - InvBase));
  const bool InvalidateMemCache = NeedsCacheInvalidation(*State, *Published, InvBase, InvEnd);
  WasmGuestMemorySeqWriteScope SeqScope;
  if (InvalidateMemCache) {
    InvalidateFlat32RangeLocked(InvBase, InvEnd);
  }
  RetiredSnapshot = std::move(State);
  State = std::move(Published);
  PermissionsEnabledMirror.store(State->PermissionsEnabled, std::memory_order_release);
  HasSharedFileMappingsMirror.store(State->HasSharedFileMappings, std::memory_order_release);
  HasWritableAuxiliaryBackingsMirror.store(State->HasWritableAuxiliaryBackings, std::memory_order_release);
  SnapshotSeq.fetch_add(1, std::memory_order_release);
  if (TouchesCode) {
    CodeWriteGeneration.fetch_add(1, std::memory_order_acq_rel);
  }
  if (InvalidateMemCache) {
    GlobalGuestMemoryEpoch.fetch_add(1, std::memory_order_acq_rel);
  }
  return 0;
}

int WasmGuestAddressSpace::ReplaceMappings(std::span<const Mapping> Mappings) noexcept {
  PreparedMappings Prepared;
  const int PrepareResult = PrepareMappings(Mappings, Prepared);
  if (PrepareResult != 0) {
    return PrepareResult;
  }

  return PublishMappings(std::move(Prepared));
}

int WasmGuestAddressSpace::ResetForExec(bool PreserveTrackedCodePages) noexcept {
  auto FreshState = std::make_shared<Snapshot>();
  std::shared_ptr<const Snapshot> RetiredSnapshot;
  std::vector<uint64_t> RetiredHighCodePages;
  {
    WasmGuestMemoryGuard Guard;
    WasmGuestMemorySeqWriteScope SeqScope;
    InvalidateFlat32RangeLocked(0, uint64_t {1} << 32);
    if (!PreserveTrackedCodePages) {
      if (auto* BM = TrackedCodeBitmap32.load(std::memory_order_acquire)) {
        std::memset(BM, 0, Flat32BitmapWords * sizeof(uint64_t));
      }
      RetiredHighCodePages = std::move(TrackedHighCodePages);
      TrackedHighCodePages.clear();
      TrackedHighCodePageCount.store(0, std::memory_order_release);
      TrackedCodePageCount.store(0, std::memory_order_release);
    }
    DirtySharedFileChunkCount.store(0, std::memory_order_release);
    RetiredSnapshot = std::move(State);
    State = std::move(FreshState);
    PermissionsEnabledMirror.store(false, std::memory_order_release);
    HasSharedFileMappingsMirror.store(false, std::memory_order_release);
    HasWritableAuxiliaryBackingsMirror.store(false, std::memory_order_release);
    SnapshotSeq.fetch_add(1, std::memory_order_release);
    CodeWriteGeneration.fetch_add(1, std::memory_order_acq_rel);
    GlobalGuestMemoryEpoch.fetch_add(1, std::memory_order_acq_rel);
    WafexBumpGuestMemoryCacheEpoch();
  }
  return 0;
}

bool WasmGuestAddressSpace::PermissionsEnabledLocked(const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return State->PermissionsEnabled;
}

bool WasmGuestAddressSpace::PermissionsEnabledLocked(const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return State->PermissionsEnabled;
}

bool WasmGuestAddressSpace::HasSharedFileMappingsLocked(const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return State->HasSharedFileMappings;
}

bool WasmGuestAddressSpace::HasSharedFileMappingsLocked(const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return State->HasSharedFileMappings;
}

void WasmGuestAddressSpace::DecrementDirtySharedFileChunkCountLocked(const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  uint64_t Current = DirtySharedFileChunkCount.load(std::memory_order_relaxed);
  while (Current > 0 && !DirtySharedFileChunkCount.compare_exchange_weak(Current, Current - 1, std::memory_order_release,
                                                                         std::memory_order_relaxed)) {
  }
}

void WasmGuestAddressSpace::ResetDirtySharedFileChunkCountLocked(const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  uint64_t DirtyCount = 0;
  if (State->HasSharedFileMappings) {
    for (const auto& Mapping : *State->SharedFileMappings) {
      if (Mapping.SharedFileChunk && Mapping.SharedFileChunk->HasDirtyPages()) {
        ++DirtyCount;
      }
    }
  }
  DirtySharedFileChunkCount.store(DirtyCount, std::memory_order_release);
}

bool WasmGuestAddressSpace::HasSharedFileMappingForInodeLocked(uint64_t Device, uint64_t Inode,
                                                               const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  if (!State->HasSharedFileMappings) {
    return false;
  }
  for (const auto& Mapping : *State->SharedFileMappings) {
    if (Mapping.FileSource && Mapping.FileSource->GetDevice() == Device && Mapping.FileSource->GetInode() == Inode) {
      return true;
    }
  }
  return false;
}

bool WasmGuestAddressSpace::HasSharedFileMappingForInodeLocked(uint64_t Device, uint64_t Inode,
                                                               const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  if (!State->HasSharedFileMappings) {
    return false;
  }
  for (const auto& Mapping : *State->SharedFileMappings) {
    if (Mapping.FileSource && Mapping.FileSource->GetDevice() == Device && Mapping.FileSource->GetInode() == Inode) {
      return true;
    }
  }
  return false;
}

bool WasmGuestAddressSpace::HasRegularFileMappingForInodeLocked(uint64_t Device, uint64_t Inode,
                                                                 const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  for (const auto& [Base, Region] : State->Regions) {
    (void)Base;
    if (!Region.BusError && Region.FileSource && Region.FileSource->IsRegularFile() &&
        Region.FileSource->GetDevice() == Device && Region.FileSource->GetInode() == Inode) {
      return true;
    }
  }
  return false;
}

namespace {

struct LastMappingCacheEntry {
  uint64_t OwnerIdentity {};
  uint64_t Seq {};
  uint64_t Base {};
  uint64_t End {};
  uint64_t HostBase {};
  uint32_t Protection {};
  uint32_t FastPathPerms {};
  bool LazyUnbacked {};
  bool BusError {};
  bool HasAuxiliary {};
  // Borrowed from the published snapshot. Use only under a memory guard
  // after FindCachedMapping has matched both address space and snapshot.
  WasmGuestSharedFileChunk* SharedChunk {};
  const WasmGuestPrivateFileState* PrivateImage {};
  uint64_t BackingOffset {};
};

inline thread_local std::array<LastMappingCacheEntry, 2> g_LastMappingCache {};
inline thread_local uint64_t g_LastMappingCacheHits {0};

const LastMappingCacheEntry* FindCachedMapping(uint64_t Identity, uint64_t Seq, uint64_t Addr, uint64_t End,
                                               bool RequireNoAux = false) noexcept {
  if (__builtin_expect(Addr >= End, 0)) {
    return nullptr;
  }
  auto& C0 = g_LastMappingCache[0];
  if (__builtin_expect(C0.OwnerIdentity == Identity && C0.Seq == Seq &&
                       (!RequireNoAux || !C0.HasAuxiliary) &&
                       Addr >= C0.Base && End <= C0.End, 1)) {
    return &C0;
  }
  auto& C1 = g_LastMappingCache[1];
  if (C1.OwnerIdentity == Identity && C1.Seq == Seq &&
      (!RequireNoAux || !C1.HasAuxiliary) &&
      Addr >= C1.Base && End <= C1.End) {
    std::swap(C0, C1);
    return &C0;
  }
  return nullptr;
}

template<typename RegionT>
void RecordCachedMapping(uint64_t Identity, uint64_t Seq, uint64_t Base, const RegionT& R,
                         uint32_t ReadPerm, uint32_t WritePerm,
                         bool (*HasPerm)(uint32_t, uint32_t)) noexcept {
  uint32_t FpPerms = 0;
  if (!R.LazyUnbacked && !R.BusError && !R.AuxiliaryReadBacking) {
    if (HasPerm(R.Protection, ReadPerm)) {
      FpPerms |= ReadPerm;
    }
    if (HasPerm(R.Protection, WritePerm) && !R.PrivateFileState && !R.SharedFileChunk) {
      FpPerms |= WritePerm;
    }
  }
  const LastMappingCacheEntry Entry {
    Identity, Seq, Base, R.End, R.HostBase, R.Protection,
    FpPerms, R.LazyUnbacked, R.BusError, static_cast<bool>(R.AuxiliaryReadBacking),
    R.Shared ? R.SharedFileChunk.get() : nullptr, R.PrivateFileState.get(),
    R.PrivateFileState ? R.PrivateFileImageOffset : R.FileOffset,
  };
  if (g_LastMappingCache[0].OwnerIdentity != Identity || g_LastMappingCache[0].Seq != Seq ||
      g_LastMappingCache[0].Base != Base) {
    g_LastMappingCache[1] = g_LastMappingCache[0];
  }
  g_LastMappingCache[0] = Entry;
}

} // namespace

uint64_t WasmGuestAddressSpace::GetLastMappingCacheHits() const noexcept {
  return g_LastMappingCacheHits;
}

WasmGuestAddressSpace::CheckResult WasmGuestAddressSpace::CheckLocked(uint64_t Address, uint64_t Length, uint32_t RequiredProtection,
                                                                      const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return CheckLockedInternal(Address, Length, RequiredProtection);
}

WasmGuestAddressSpace::CheckResult WasmGuestAddressSpace::CheckLocked(uint64_t Address, uint64_t Length, uint32_t RequiredProtection,
                                                                      const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return CheckLockedInternal(Address, Length, RequiredProtection);
}

WasmGuestAddressSpace::CheckResult WasmGuestAddressSpace::CheckLockedInternal(uint64_t Address, uint64_t Length,
                                                                              uint32_t RequiredProtection) const noexcept {
  if (Length == 0) {
    return {CheckKind::None, Address};
  }

  const bool Overflows = Length > std::numeric_limits<uint64_t>::max() - Address;
  const uint64_t End = Overflows ? std::numeric_limits<uint64_t>::max() : Address + Length;
  const uint64_t CurSeq = SnapshotSeq.load(std::memory_order_relaxed);
  if (!Overflows) {
    if (const auto* Cached = FindCachedMapping(Identity, CurSeq, Address, End)) {
      ++g_LastMappingCacheHits;
      if (!HasEffectiveProtection(Cached->Protection, RequiredProtection)) {
        return {CheckKind::Protection, Address, Cached->Protection};
      }
      if (Cached->BusError) {
        return {CheckKind::BusError, Address};
      }
      return {CheckKind::None, Address};
    }
  }

  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(Address);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > Address) {
      RegionIt = Previous;
    }
  }

  uint64_t Cursor = Address;
  while (Cursor < End) {
    if (RegionIt == Regions.end() || RegionIt->first > Cursor || RegionIt->second.End <= Cursor) {
      return {CheckKind::Unmapped, Cursor};
    }
    if (Cursor == Address && !Overflows && End <= RegionIt->second.End) {
      RecordCachedMapping(Identity, CurSeq, RegionIt->first, RegionIt->second, Read, Write, HasEffectiveProtection);
    }
    if (!HasEffectiveProtection(RegionIt->second.Protection, RequiredProtection)) {
      return {CheckKind::Protection, Cursor, RegionIt->second.Protection};
    }
    if (RegionIt->second.BusError) {
      return {CheckKind::BusError, Cursor};
    }

    Cursor = std::min(End, RegionIt->second.End);
    ++RegionIt;
  }

  if (Overflows) {
    return {CheckKind::Unmapped, std::numeric_limits<uint64_t>::max()};
  }
  return {CheckKind::None, Address};
}

void WasmGuestAddressSpace::MarkPrivateFileCowLocked(uint64_t Address, uint64_t Length, const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  if (Length == 0 || Length > std::numeric_limits<uint64_t>::max() - Address || !State->PermissionsEnabled) {
    return;
  }

  const uint64_t End = Address + Length;
  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(Address);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > Address) {
      RegionIt = Previous;
    }
  }

  uint64_t Cursor = Address;
  while (Cursor < End) {
    if (RegionIt == Regions.end() || RegionIt->first > Cursor || RegionIt->second.End <= Cursor) {
      return;
    }

    const Region& Region = RegionIt->second;
    const uint64_t RegionOffset = Cursor - RegionIt->first;
    const uint64_t SpanLength = std::min(End, Region.End) - Cursor;
    if (Region.PrivateFileState && RegionOffset <= std::numeric_limits<uint64_t>::max() - Region.PrivateFileImageOffset) {
      Region.PrivateFileState->MarkCowRange(Region.PrivateFileImageOffset + RegionOffset, SpanLength);
    }

    Cursor += SpanLength;
    ++RegionIt;
  }
}

bool WasmGuestAddressSpace::TryStoreFileLocked(uint64_t Address, uint64_t HostAddress, std::span<const uint8_t> Bytes,
                                               const WasmGuestMemoryReadGuard& Guard, uint32_t BulkLength) noexcept {
  return TryStoreFilePageLocked(Address, HostAddress, {Bytes, BulkLength}, Guard);
}

bool WasmGuestAddressSpace::TryStoreFilePageLocked(uint64_t Address, uint64_t HostAddress,
                                                  const FileBackingDetail::PageStore& Store,
                                                  const WasmGuestMemoryReadGuard& Guard) noexcept {
  if (!PermissionsEnabledLocked(Guard) || Store.Bytes.empty() || Store.Size() > GuestPageSize - (Address & WasmMemoryPageMask) ||
      Address > std::numeric_limits<uint64_t>::max() - Store.Size()) {
    return false;
  }
  // The just-completed translation normally populated the region cache. Do
  // not cache a writable host page. File mutations can clear COW bits
  // without replacing a mapping, and shared stores need exact dirty bytes.
  const auto* Cached = FindCachedMapping(Identity, SnapshotSeq.load(std::memory_order_relaxed), Address, Address + Store.Size(), true);
  if (!Cached || (!Cached->SharedChunk && !Cached->PrivateImage) || Cached->BusError || Cached->LazyUnbacked ||
      !HasEffectiveProtection(Cached->Protection, Write) || IsTrackedCodePageLocked(Address)) {
    return false;
  }
  const auto Offset = Address - Cached->Base;
  if (HostAddress < Cached->HostBase || HostAddress - Cached->HostBase != Offset ||
      Offset > std::numeric_limits<uint64_t>::max() - Cached->BackingOffset) {
    return false;
  }
  const auto BackingOffset = Cached->BackingOffset + Offset;
  if (Cached->PrivateImage) {
    // Mapping and image offsets are page aligned. The first write still
    // needs the exclusive guard to detach this page from file updates.
    if (!Cached->PrivateImage->IsCowPage(BackingOffset)) {
      return false;
    }
    return Store.Commit(HostAddress);
  }
  return Cached->SharedChunk->TryStorePage(BackingOffset, HostAddress, Store, DirtySharedFileChunkCount);
}

void WasmGuestAddressSpace::MarkSharedFileWriteLocked(uint64_t Address, uint64_t Length,
                                                       const WasmGuestMemoryGuard& Guard) noexcept {
  (void)Guard;
  if (Length == 0 || Length > std::numeric_limits<uint64_t>::max() - Address || !State->PermissionsEnabled) {
    return;
  }

  const uint64_t End = Address + Length;
  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(Address);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > Address) {
      RegionIt = Previous;
    }
  }

  uint64_t Cursor = Address;
  while (Cursor < End) {
    if (RegionIt == Regions.end() || RegionIt->first > Cursor || RegionIt->second.End <= Cursor) {
      return;
    }

    const Region& Region = RegionIt->second;
    const uint64_t RegionOffset = Cursor - RegionIt->first;
    const uint64_t SpanLength = std::min(End, Region.End) - Cursor;
    if (Region.Shared && !Region.BusError && Region.SharedFileChunk &&
        RegionOffset <= std::numeric_limits<uint64_t>::max() - Region.FileOffset) {
      const bool WasDirty = Region.SharedFileChunk->HasDirtyPages();
      Region.SharedFileChunk->MarkDirtyRange(Region.FileOffset + RegionOffset, SpanLength);
      if (!WasDirty && Region.SharedFileChunk->HasDirtyPages()) {
        DirtySharedFileChunkCount.fetch_add(1, std::memory_order_release);
      }
    }

    Cursor += SpanLength;
    ++RegionIt;
  }
}

WasmGuestAddressSpace::FutexMappingResult
WasmGuestAddressSpace::CheckFutexMappingLocked(uint64_t Address, const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return CheckFutexMappingLockedInternal(Address);
}

WasmGuestAddressSpace::FutexMappingResult
WasmGuestAddressSpace::CheckFutexMappingLocked(uint64_t Address, const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return CheckFutexMappingLockedInternal(Address);
}

WasmGuestAddressSpace::FutexMappingResult
WasmGuestAddressSpace::CheckFutexMappingLockedInternal(uint64_t Address) const noexcept {
  constexpr uint64_t FutexWordSize = sizeof(uint32_t);
  const CheckResult Check = CheckLockedInternal(Address, FutexWordSize, Read);
  if (Check.Kind != CheckKind::None) {
    return {Check.Kind, Check.Address, false};
  }

  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(Address);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > Address) {
      RegionIt = Previous;
    }
  }
  if (RegionIt == Regions.end() || RegionIt->first > Address || RegionIt->second.End <= Address) {
    return {CheckKind::Unmapped, Address, false};
  }
  if (RegionIt->second.AuxiliaryReadBacking) {
    // Futex callers require a primary-memory pointer address; an auxiliary
    // byte offset must never escape through this pointer-oriented result.
    return {CheckKind::Protection, Address, false};
  }

  // Guest mappings are page-granular and futex words are naturally aligned,
  // so a valid four-byte word cannot straddle regions with different modes.
  const uint64_t RegionDelta = Address - RegionIt->first;
  uint64_t FileOffset = RegionIt->second.FileOffset;
  if (RegionIt->second.FileSource) {
    if (RegionDelta > std::numeric_limits<uint64_t>::max() - FileOffset) {
      return {CheckKind::Unmapped, Address, false};
    }
    FileOffset += RegionDelta;
  }
  if (RegionIt->second.HostBase > std::numeric_limits<uint64_t>::max() - RegionDelta) {
    return {CheckKind::Unmapped, Address, false};
  }
  const uint64_t BackingAddress = RegionIt->second.HostBase + RegionDelta;
  return {CheckKind::None, Address, RegionIt->second.Shared, RegionIt->second.FileSource, RegionIt->second.BackingOwner, FileOffset,
          BackingAddress};
}

bool WasmGuestAddressSpace::HasOtherFutexAliasLocked(uint64_t GuestAddress, uint64_t HostAddress, uint64_t Length,
                                                      const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  if (Length == 0) {
    return false;
  }
  if (Length > std::numeric_limits<uint64_t>::max() - GuestAddress ||
      Length > std::numeric_limits<uint64_t>::max() - HostAddress) {
    // Malformed ranges cannot be proven free of aliases.
    return true;
  }

  const uint64_t GuestEnd = GuestAddress + Length;
  const uint64_t HostEnd = HostAddress + Length;
  for (const auto& [RegionGuestBase, Region] : State->Regions) {
    if (Region.BusError || Region.LazyUnbacked || Region.AuxiliaryReadBacking) {
      continue;
    }
    if (Region.End < RegionGuestBase) {
      return true;
    }
    const uint64_t RegionLength = Region.End - RegionGuestBase;
    if (RegionLength > std::numeric_limits<uint64_t>::max() - Region.HostBase) {
      return true;
    }
    const uint64_t RegionHostEnd = Region.HostBase + RegionLength;
    const uint64_t OverlapHostBegin = std::max(HostAddress, Region.HostBase);
    const uint64_t OverlapHostEnd = std::min(HostEnd, RegionHostEnd);
    if (OverlapHostBegin >= OverlapHostEnd) {
      continue;
    }

    const uint64_t OverlapLength = OverlapHostEnd - OverlapHostBegin;
    const uint64_t TargetGuestBegin = GuestAddress + (OverlapHostBegin - HostAddress);
    const uint64_t OtherGuestBegin = RegionGuestBase + (OverlapHostBegin - Region.HostBase);
    if (TargetGuestBegin != OtherGuestBegin || OverlapLength > GuestEnd - TargetGuestBegin) {
      return true;
    }
  }
  return false;
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, uint32_t RequiredProtection, const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, RequiredProtection, false);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, uint32_t RequiredProtection, const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, RequiredProtection, false);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateReadLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, Read, true);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateReadLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, Read, true);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateWriteLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, Write, true);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateWriteLocked(
  uint64_t GuestAddress, uint64_t RequestedLength, const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return TranslateLockedInternal(GuestAddress, RequestedLength, Write, true);
}

WasmGuestAddressSpace::TranslationResult WasmGuestAddressSpace::TranslateLockedInternal(
  uint64_t GuestAddress, uint64_t RequestedLength, uint32_t RequiredProtection, bool AllowAuxiliaryBacking) const noexcept {
  if (RequestedLength == 0) {
    return {CheckKind::None, GuestAddress, GuestAddress, 0};
  }

  const uint64_t CurSeq = SnapshotSeq.load(std::memory_order_relaxed);
  if (const auto* Cached = FindCachedMapping(Identity, CurSeq, GuestAddress, GuestAddress + 1, true)) {
    ++g_LastMappingCacheHits;
    if (!HasEffectiveProtection(Cached->Protection, RequiredProtection) ||
        Cached->LazyUnbacked) {
      return {CheckKind::Protection, GuestAddress, 0, 0, Cached->Protection};
    }
    if (Cached->BusError) {
      return {CheckKind::BusError, GuestAddress, 0, 0};
    }
    const uint64_t HostAddress = Cached->HostBase + (GuestAddress - Cached->Base);
    const uint64_t Available = Cached->End - GuestAddress;
    const uint64_t SpanLength = std::min(RequestedLength, Available);
    bool RequiresWriteTracking = (Cached->FastPathPerms & Write) == 0;
    if (!RequiresWriteTracking && (RequiredProtection & Write) != 0 &&
        HasTrackedCodePageInRangeLocked(GuestAddress, SpanLength)) {
      RequiresWriteTracking = true;
    }
    return {CheckKind::None, GuestAddress, HostAddress, SpanLength, 0, nullptr, RequiresWriteTracking};
  }

  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(GuestAddress);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > GuestAddress) {
      RegionIt = Previous;
    }
  }

  if (RegionIt == Regions.end() || RegionIt->first > GuestAddress || RegionIt->second.End <= GuestAddress) {
    return {CheckKind::Unmapped, GuestAddress, 0, 0};
  }
  const Region& R = RegionIt->second;
  if (!R.AuxiliaryReadBacking) {
    RecordCachedMapping(Identity, CurSeq, RegionIt->first, R, Read, Write, HasEffectiveProtection);
  }
  if (!HasEffectiveProtection(R.Protection, RequiredProtection)) {
    return {CheckKind::Protection, GuestAddress, 0, 0, R.Protection};
  }
  if (R.LazyUnbacked) {
    return {CheckKind::Protection, GuestAddress, 0, 0, R.Protection};
  }
  if (R.BusError) {
    return {CheckKind::BusError, GuestAddress, 0, 0};
  }
  if (R.AuxiliaryReadBacking) {
    if (!AllowAuxiliaryBacking ||
        ((RequiredProtection & Write) != 0 && (!R.Shared || !R.AuxiliaryReadBacking->IsWritable()))) {
      return {CheckKind::Protection, GuestAddress, 0, 0, R.Protection};
    }
  }

  const uint64_t HostAddress = R.HostBase + (GuestAddress - RegionIt->first);
  const uint64_t Available = R.End - GuestAddress;
  const uint64_t SpanLength = std::min(RequestedLength, Available);
  bool RequiresWriteTracking =
    static_cast<bool>(R.PrivateFileState) || static_cast<bool>(R.SharedFileChunk) || static_cast<bool>(R.AuxiliaryReadBacking);
  if (!RequiresWriteTracking && (RequiredProtection & Write) != 0 &&
      HasTrackedCodePageInRangeLocked(GuestAddress, SpanLength)) {
    RequiresWriteTracking = true;
  }
  return {CheckKind::None, GuestAddress, HostAddress, SpanLength, 0,
          R.AuxiliaryReadBacking.get(), RequiresWriteTracking};
}

std::optional<WasmGuestAddressSpace::FastPathPageInfo> WasmGuestAddressSpace::TryGetFastPathPageLocked(
  uint64_t GuestPage, const WasmGuestMemoryGuard& Guard) const noexcept {
  (void)Guard;
  return TryGetFastPathPageLockedInternal(GuestPage);
}

std::optional<WasmGuestAddressSpace::FastPathPageInfo> WasmGuestAddressSpace::TryGetFastPathPageLocked(
  uint64_t GuestPage, const WasmGuestMemoryReadGuard& Guard) const noexcept {
  (void)Guard;
  return TryGetFastPathPageLockedInternal(GuestPage);
}

std::optional<WasmGuestAddressSpace::FastPathPageInfo> WasmGuestAddressSpace::TryGetFastPathPageLockedInternal(
  uint64_t GuestPage) const noexcept {
  if (!State->PermissionsEnabled || GuestPage > std::numeric_limits<uint64_t>::max() - WasmMemoryPageSize) {
    return std::nullopt;
  }
  const uint64_t PageEnd = GuestPage + WasmMemoryPageSize;
  const uint64_t CurSeq = SnapshotSeq.load(std::memory_order_relaxed);
  if (const auto* Cached = FindCachedMapping(Identity, CurSeq, GuestPage, PageEnd)) {
    ++g_LastMappingCacheHits;
    uint32_t Perms = Cached->FastPathPerms;
    if ((Perms & Write) != 0 && IsTrackedCodePageLocked(GuestPage)) {
      Perms &= ~Write;
    }
    if (Perms == 0) {
      return std::nullopt;
    }
    const uint64_t HostPage = Cached->HostBase + (GuestPage - Cached->Base);
    return FastPathPageInfo {HostPage, Perms};
  }

  const auto& Regions = State->Regions;
  auto RegionIt = Regions.upper_bound(GuestPage);
  if (RegionIt != Regions.begin()) {
    auto Previous = std::prev(RegionIt);
    if (Previous->second.End > GuestPage) {
      RegionIt = Previous;
    }
  }
  if (RegionIt == Regions.end() || RegionIt->first > GuestPage || RegionIt->second.End < PageEnd) {
    return std::nullopt;
  }
  const Region& R = RegionIt->second;
  RecordCachedMapping(Identity, CurSeq, RegionIt->first, R, Read, Write, HasEffectiveProtection);
  uint32_t Perms = g_LastMappingCache[0].FastPathPerms;
  if ((Perms & Write) != 0 && IsTrackedCodePageLocked(GuestPage)) {
    Perms &= ~Write;
  }
  if (Perms == 0) {
    return std::nullopt;
  }
  const uint64_t HostPage = R.HostBase + (GuestPage - RegionIt->first);
  return FastPathPageInfo {HostPage, Perms};
}
} // namespace FEXCore::CPU
