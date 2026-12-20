// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/AnonymousMapping.h"
#include "Interface/Core/Runtime/SharedAnonymousBacking.h"

#include <cerrno>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint32_t ValidProtectionMask =
    FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write | FEXCore::CPU::WasmGuestAddressSpace::Execute;

  std::optional<WasmAnonymousMapping> Fail(int Error) noexcept {
    errno = Error;
    return std::nullopt;
  }

  std::optional<std::uint64_t> FindGuestRange(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t RequestedAddress,
                                              std::uint64_t Length, std::uint64_t Limit,
                                              std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges) noexcept {
    if (Limit <= GuestPageSize || Length > Limit - GuestPageSize) {
      errno = ENOMEM;
      return std::nullopt;
    }

    struct Range {
      std::uint64_t Base;
      std::uint64_t End;
    };

    thread_local std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
    struct ClearMappingsGuard {
      std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Vec;
      ~ClearMappingsGuard() noexcept {
        Vec.clear();
      }
    } MappingsGuard {Mappings};
    Mappings.clear();
    if (const int Result = AddressSpace.CaptureMappings(Mappings); Result != 0) {
      errno = Result < 0 ? -Result : EIO;
      return std::nullopt;
    }

    thread_local std::vector<Range> Occupied;
    Occupied.clear();
    try {
      if (Mappings.size() > std::numeric_limits<std::size_t>::max() - AdditionalOccupiedRanges.size()) {
        errno = ENOMEM;
        return std::nullopt;
      }
      Occupied.reserve(Mappings.size() + AdditionalOccupiedRanges.size());

      auto PushMerged = [&](std::uint64_t Base, std::uint64_t RangeLength) {
        if (Base >= Limit || RangeLength == 0) {
          return;
        }
        const std::uint64_t End =
          RangeLength > std::numeric_limits<std::uint64_t>::max() - Base ? std::numeric_limits<std::uint64_t>::max() : Base + RangeLength;
        const std::uint64_t ClippedEnd = std::min(End, Limit);
        if (Base < ClippedEnd) {
          if (!Occupied.empty() && Occupied.back().End >= Base) {
            Occupied.back().End = std::max(Occupied.back().End, ClippedEnd);
          } else {
            Occupied.push_back({Base, ClippedEnd});
          }
        }
      };

      const bool AdditionalSorted = std::is_sorted(
        AdditionalOccupiedRanges.begin(), AdditionalOccupiedRanges.end(),
        [](const auto& Left, const auto& Right) { return Left.first < Right.first; });
      if (AdditionalSorted) {
        std::size_t I = 0;
        std::size_t J = 0;
        while (I < Mappings.size() && J < AdditionalOccupiedRanges.size()) {
          if (Mappings[I].Base <= AdditionalOccupiedRanges[J].first) {
            PushMerged(Mappings[I].Base, Mappings[I].Length);
            ++I;
          } else {
            PushMerged(AdditionalOccupiedRanges[J].first, AdditionalOccupiedRanges[J].second);
            ++J;
          }
        }
        while (I < Mappings.size()) {
          PushMerged(Mappings[I].Base, Mappings[I].Length);
          ++I;
        }
        while (J < AdditionalOccupiedRanges.size()) {
          PushMerged(AdditionalOccupiedRanges[J].first, AdditionalOccupiedRanges[J].second);
          ++J;
        }
      } else {
        for (const auto& Mapping : Mappings) {
          if (Mapping.Base < Limit && Mapping.Length != 0) {
            const std::uint64_t End =
              Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base
                ? std::numeric_limits<std::uint64_t>::max()
                : Mapping.Base + Mapping.Length;
            const std::uint64_t ClippedEnd = std::min(End, Limit);
            if (Mapping.Base < ClippedEnd) {
              Occupied.push_back({Mapping.Base, ClippedEnd});
            }
          }
        }
        for (const auto& [Base, RangeLength] : AdditionalOccupiedRanges) {
          if (Base < Limit && RangeLength != 0) {
            const std::uint64_t End =
              RangeLength > std::numeric_limits<std::uint64_t>::max() - Base
                ? std::numeric_limits<std::uint64_t>::max()
                : Base + RangeLength;
            const std::uint64_t ClippedEnd = std::min(End, Limit);
            if (Base < ClippedEnd) {
              Occupied.push_back({Base, ClippedEnd});
            }
          }
        }
        std::sort(Occupied.begin(), Occupied.end(), [](const Range& Left, const Range& Right) {
          return Left.Base < Right.Base || (Left.Base == Right.Base && Left.End < Right.End);
        });
        std::size_t MergedCount = 0;
        for (const Range& Existing : Occupied) {
          if (MergedCount != 0 && Occupied[MergedCount - 1].End >= Existing.Base) {
            Occupied[MergedCount - 1].End = std::max(Occupied[MergedCount - 1].End, Existing.End);
          } else {
            Occupied[MergedCount++] = Existing;
          }
        }
        Occupied.resize(MergedCount);
      }
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return std::nullopt;
    } catch (const std::length_error&) {
      errno = ENOMEM;
      return std::nullopt;
    }

    const auto IsFree = [&](std::uint64_t Candidate) {
      if (Candidate < GuestPageSize || Candidate > Limit || Length > Limit - Candidate) {
        return false;
      }
      const std::uint64_t End = Candidate + Length;
      const auto It = std::lower_bound(Occupied.begin(), Occupied.end(), Candidate,
                                       [](const Range& Existing, std::uint64_t Address) { return Existing.End <= Address; });
      return It == Occupied.end() || It->Base >= End;
    };

    // Linux treats a non-fixed address as a hint. Honor it when it points into a
    // free range, but never truncate an out-of-range hint into the 32-bit space.
    if (RequestedAddress != 0 && RequestedAddress < Limit) {
      const std::uint64_t Hint = RequestedAddress & ~(GuestPageSize - 1);
      if (IsFree(Hint)) {
        return Hint;
      }
    }

    std::uint64_t Candidate = (Limit - Length) & ~(GuestPageSize - 1);
    for (auto It = Occupied.rbegin(); It != Occupied.rend(); ++It) {
      if (It->Base >= Candidate + Length) {
        continue;
      }
      if (It->End <= Candidate) {
        break;
      }
      if (It->Base < Length + GuestPageSize) {
        errno = ENOMEM;
        return std::nullopt;
      }
      Candidate = (It->Base - Length) & ~(GuestPageSize - 1);
    }

    if (!IsFree(Candidate)) {
      errno = ENOMEM;
      return std::nullopt;
    }
    return Candidate;
  }
} // namespace

std::optional<std::uint64_t>
FindFreeWasmGuestRange(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t RequestedAddress, std::uint64_t Length,
                       std::uint64_t Limit, std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges) noexcept {
  return FindGuestRange(AddressSpace, RequestedAddress, Length, Limit, AdditionalOccupiedRanges);
}

std::optional<WasmAnonymousMapping>
PrepareWasmAnonymousMapping(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t RequestedAddress, std::uint64_t Length,
                            std::uint32_t Protection, bool Fixed, bool NoReplace, bool Shared, std::uint64_t GuestAddressLimit,
                            std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges,
                            std::uint32_t MaximumProtection, bool GrowDown) noexcept {
  if (Length == 0 || (Protection & ~ValidProtectionMask) != 0 || (MaximumProtection & ~ValidProtectionMask) != 0) {
    return Fail(EINVAL);
  }
  if ((Protection & ~MaximumProtection) != 0) {
    return Fail(EACCES);
  }
  if (Length > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
    return Fail(ENOMEM);
  }

  const std::uint64_t GuestLength = (Length + GuestPageSize - 1) & ~(GuestPageSize - 1);
  const bool NeedsGuestPlacement = GuestAddressLimit != 0 && !Fixed && !NoReplace;
  const bool ExactAddress = Fixed || NoReplace || NeedsGuestPlacement;
  if (ExactAddress && ((!NeedsGuestPlacement && (RequestedAddress & (GuestPageSize - 1)) != 0) ||
                       (!NeedsGuestPlacement && GuestLength > std::numeric_limits<std::uint64_t>::max() - RequestedAddress))) {
    return Fail(EINVAL);
  }

  if (GuestAddressLimit != 0 && !NeedsGuestPlacement &&
      (RequestedAddress >= GuestAddressLimit || GuestLength > GuestAddressLimit - RequestedAddress)) {
    return Fail(ENOMEM);
  }

  // Lazy PROT_NONE private anonymous reservation: skip backing allocation until
  // mprotect() enables Read/Write/Execute on a subrange.
  if (Protection == 0 && !Shared) {
    constexpr std::uint64_t DefaultLazyPlacementLimit = 1ULL << 46;
    std::uint64_t LazyGuestBase = RequestedAddress;
    if (!Fixed && !NoReplace) {
      const std::uint64_t PlacementLimit = GuestAddressLimit != 0 ? GuestAddressLimit : DefaultLazyPlacementLimit;
      const auto SelectedAddress =
        FindFreeWasmGuestRange(AddressSpace, RequestedAddress, GuestLength, PlacementLimit, AdditionalOccupiedRanges);
      if (!SelectedAddress) {
        return std::nullopt;
      }
      LazyGuestBase = *SelectedAddress;
    } else if ((LazyGuestBase & (GuestPageSize - 1)) != 0 ||
               GuestLength > std::numeric_limits<std::uint64_t>::max() - LazyGuestBase) {
      return Fail(EINVAL);
    }

    FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
    const bool Replace = Fixed && !NoReplace;
    const int PrepareResult = AddressSpace.PrepareMapBacking(LazyGuestBase, 0, GuestLength, 0, Replace, Prepared, {}, MaximumProtection,
                                                             false, GrowDown, {}, 0, false, false, true);
    if (PrepareResult != 0) {
      return Fail(PrepareResult < 0 ? -PrepareResult : EIO);
    }

    WasmAnonymousMapping Result;
    Result.GuestBase = LazyGuestBase;
    Result.Length = GuestLength;
    Result.Prepared = std::move(Prepared);
    Result.MaximumProtection = MaximumProtection;
    return Result;
  }

  // Guest mappings in this software address space retain the same backing
  // owner for shared aliases. When guest placement is requested, resolve the
  // free guest range before allocating host backing so out-of-space requests
  // fail fast without transient backing allocations.
  std::uint64_t GuestBase = RequestedAddress;
  if (NeedsGuestPlacement) {
    const auto SelectedAddress =
      FindFreeWasmGuestRange(AddressSpace, RequestedAddress, GuestLength, GuestAddressLimit, AdditionalOccupiedRanges);
    if (!SelectedAddress) {
      return std::nullopt;
    }
    GuestBase = *SelectedAddress;
  }

  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> Backing = FEXCore::CPU::WasmGuestBacking::Allocate(GuestLength);
  if (!Backing) {
    return std::nullopt;
  }

  std::uint64_t HostBase = Backing->HostBase();
  if (!ExactAddress && !NeedsGuestPlacement) {
    GuestBase = HostBase;
  }

  // Host pages are normally at least 4 KiB. If a host uses smaller pages, an
  // anonymous mmap base may not meet the guest's 4 KiB direct-map alignment;
  // reserve enough extra backing to choose an aligned subrange safely.
  if (!ExactAddress && (HostBase & (GuestPageSize - 1)) != 0) {
    if (GuestLength > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
      return Fail(ENOMEM);
    }
    Backing.reset();
    Backing = FEXCore::CPU::WasmGuestBacking::Allocate(GuestLength + GuestPageSize - 1);
    if (!Backing) {
      return std::nullopt;
    }

    const std::uint64_t UnalignedBase = Backing->HostBase();
    const std::uint64_t Offset = (GuestPageSize - (UnalignedBase & (GuestPageSize - 1))) & (GuestPageSize - 1);
    if (UnalignedBase > std::numeric_limits<std::uint64_t>::max() - Offset || Offset > Backing->Length() || GuestLength > Backing->Length() - Offset) {
      return Fail(ENOMEM);
    }
    HostBase = UnalignedBase + Offset;
    GuestBase = GuestAddressLimit != 0 ? GuestBase : HostBase;
  }

  std::shared_ptr<const FEXCore::CPU::WasmGuestSharedAnonymousSource> SharedAnonymousSource;
  if (Shared) {
    SharedAnonymousSource = FEXCore::CPU::WasmGuestSharedAnonymousSource::Create(Backing, HostBase, GuestLength);
    if (!SharedAnonymousSource) {
      return Fail(errno > 0 ? errno : ENOMEM);
    }
  }

  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  const bool Replace = Fixed && !NoReplace;
  const std::shared_ptr<void> BackingOwner {Backing};
  const int PrepareResult = AddressSpace.PrepareMapBacking(GuestBase, HostBase, GuestLength, Protection, Replace, Prepared, BackingOwner,
                                                           MaximumProtection, Shared, GrowDown, SharedAnonymousSource, 0);
  if (PrepareResult != 0) {
    // The legacy unconstrained path uses the backing address as its guest
    // address. If that identity choice collides, fail instead of replacing a VMA.
    if (!ExactAddress && PrepareResult == -EEXIST) {
      return Fail(ENOMEM);
    }
    return Fail(PrepareResult < 0 ? -PrepareResult : EIO);
  }

  WasmAnonymousMapping Result;
  Result.GuestBase = GuestBase;
  Result.Length = GuestLength;
  Result.Backing = std::move(Backing);
  Result.SharedAnonymousSource = std::move(SharedAnonymousSource);
  Result.Prepared = std::move(Prepared);
  Result.MaximumProtection = MaximumProtection;
  return Result;
}
} // namespace FEX::HLE
