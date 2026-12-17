// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/PrivateFileMapping.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint64_t DefaultGuestAddressLimit = 1ULL << 48;
  constexpr std::uint32_t ValidProtectionMask =
    FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write | FEXCore::CPU::WasmGuestAddressSpace::Execute;

  static_assert(sizeof(void*) == sizeof(std::uint64_t));
  static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

  std::optional<WasmAnonymousMapping> Fail(int Error) noexcept {
    errno = Error;
    return std::nullopt;
  }
} // namespace

std::optional<WasmAnonymousMapping> PrepareWasmPrivateFileMapping(
  FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t Address, std::uint64_t Length, std::uint32_t Protection, bool Fixed,
  bool NoReplace, std::int32_t FD, std::int64_t Offset, bool Shared, std::uint64_t GuestAddressLimit,
  std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges,
  const WasmAuxiliaryFileMappingSession* Auxiliary) noexcept {
  if (Length == 0 || (Protection & ~ValidProtectionMask) != 0 || Offset < 0 || (static_cast<std::uint64_t>(Offset) & (GuestPageSize - 1)) != 0) {
    return Fail(EINVAL);
  }
  if (Auxiliary != nullptr) {
    constexpr std::uint32_t AuxiliaryProtectionMask =
      FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write;
    if (!Shared || (Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0 ||
        (!Auxiliary->Writable && Protection != 0 && Protection != FEXCore::CPU::WasmGuestAddressSpace::Read) ||
        (Auxiliary->Writable && (Protection & ~AuxiliaryProtectionMask) != 0)) {
      return Fail(EOPNOTSUPP);
    }
  }
  if (Auxiliary != nullptr && (!Auxiliary->Memory || !Auxiliary->Client)) {
    return Fail(EINVAL);
  }
  if (Length > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
    return Fail(ENOMEM);
  }

  const std::uint64_t GuestLength = (Length + GuestPageSize - 1) & ~(GuestPageSize - 1);
  const bool ExactAddress = Fixed || NoReplace;
  const bool NeedsGuestPlacement = (GuestAddressLimit != 0 || Auxiliary != nullptr) && !ExactAddress;
  if (ExactAddress && ((Address & (GuestPageSize - 1)) != 0 || GuestLength > std::numeric_limits<std::uint64_t>::max() - Address)) {
    return Fail(EINVAL);
  }
  if (GuestAddressLimit != 0 && !NeedsGuestPlacement && (Address >= GuestAddressLimit || GuestLength > GuestAddressLimit - Address)) {
    return Fail(ENOMEM);
  }

  std::optional<std::uint64_t> SelectedGuestAddress;
  if (NeedsGuestPlacement) {
    const std::uint64_t PlacementLimit = GuestAddressLimit != 0 ? GuestAddressLimit : DefaultGuestAddressLimit;
    SelectedGuestAddress = FindFreeWasmGuestRange(AddressSpace, Address, GuestLength, PlacementLimit, AdditionalOccupiedRanges);
    if (!SelectedGuestAddress) {
      return std::nullopt;
    }
  }

  const std::uint64_t FileOffset = static_cast<std::uint64_t>(Offset);
  std::optional<FEXCore::CPU::WasmGuestFileBacking> FileBacking;
  std::optional<FEXCore::CPU::WasmGuestFileSourceInfo> FileSourceInfo;
  if (Shared) {
    const bool AuxiliaryWritable = Auxiliary != nullptr && Auxiliary->Writable;
    const bool GuestRequestsWrite = (Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0;
    FileSourceInfo = AuxiliaryWritable ? FEXCore::CPU::WasmGuestBacking::InspectBrokeredWritableFile(FD) :
                                         FEXCore::CPU::WasmGuestBacking::OpenFileSource(FD, true, GuestRequestsWrite);
    if (!FileSourceInfo) {
      return std::nullopt;
    }
    if (Auxiliary != nullptr && !FileSourceInfo->FileSource->IsRegularFile()) {
      return Fail(EOPNOTSUPP);
    }
    if (AuxiliaryWritable && Auxiliary->ManagedFileIdentity &&
        (FileSourceInfo->FileSource->GetDevice() != Auxiliary->ManagedFileIdentity->first ||
         FileSourceInfo->FileSource->GetInode() != Auxiliary->ManagedFileIdentity->second)) {
      return Fail(EACCES);
    }

    if (FileSourceInfo->FileSource->IsRegularFile()) {
      const std::uint64_t MaximumOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
      if (FileOffset > MaximumOffset || GuestLength > MaximumOffset - FileOffset) {
        return Fail(EOVERFLOW);
      }
      if (FileSourceInfo->FileSize > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
        return Fail(EOVERFLOW);
      }

      const std::uint64_t RoundedEOF = (FileSourceInfo->FileSize + GuestPageSize - 1) & ~(GuestPageSize - 1);
      const std::uint64_t FileAccessibleLength = FileOffset < RoundedEOF ? std::min(GuestLength, RoundedEOF - FileOffset) : 0;

      const bool Replace = Fixed && !NoReplace;
      std::uint64_t GuestBase = ExactAddress ? Address : NeedsGuestPlacement ? *SelectedGuestAddress : 0;
      const bool GuestBaseFromBacking = !ExactAddress && !NeedsGuestPlacement;
      const std::uint32_t MaximumProtection =
        Auxiliary != nullptr
          ? FEXCore::CPU::WasmGuestAddressSpace::Read |
              (AuxiliaryWritable && FileSourceInfo->FileSource->IsWritable() ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0)
          : FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Execute |
              (FileSourceInfo->FileSource->IsWritable() ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0);

      // If the range is entirely beyond rounded EOF, no page backing exists
      // from which to choose the direct-map hint. Select a normal free guest
      // range instead of returning address zero as a pseudo mapping.
      if (FileAccessibleLength == 0 && GuestBaseFromBacking) {
        // The default x86-64 user range is TASK_MAX_64BIT (1 << 48); callers
        // with an explicit guest limit pass that narrower bound here.
        const std::uint64_t PlacementLimit = GuestAddressLimit != 0 ? GuestAddressLimit : DefaultGuestAddressLimit;
        SelectedGuestAddress = FindFreeWasmGuestRange(AddressSpace, Address, GuestLength, PlacementLimit, AdditionalOccupiedRanges);
        if (!SelectedGuestAddress) {
          return std::nullopt;
        }
        GuestBase = *SelectedGuestAddress;
      }

      using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
      std::vector<Mapping> Overlays;
      try {
        const std::uint64_t PageCount = FileAccessibleLength / GuestPageSize;
        if (PageCount > std::numeric_limits<std::size_t>::max() - 1) {
          return Fail(ENOMEM);
        }
        Overlays.reserve(static_cast<std::size_t>(PageCount + (FileAccessibleLength != GuestLength)));

        for (std::uint64_t OffsetInMapping = 0; OffsetInMapping < FileAccessibleLength; OffsetInMapping += GuestPageSize) {
          if (FileOffset > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping ||
              GuestBase > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping) {
            return Fail(EOVERFLOW);
          }
          const std::uint64_t PageFileOffset = FileOffset + OffsetInMapping;
          const std::uint64_t ValidBytes =
            PageFileOffset < FileSourceInfo->FileSize ? std::min<std::uint64_t>(GuestPageSize, FileSourceInfo->FileSize - PageFileOffset) : 0;

          if (Auxiliary != nullptr) {
            std::uint64_t AuxiliaryOffset {};
            const std::int32_t LeaseFD = AuxiliaryWritable ? FD : FileSourceInfo->FileSource->GetFileDescriptor();
            auto AuxiliaryPage = FEXCore::CPU::WasmGuestAuxiliaryReadBacking::Acquire(
              Auxiliary->Memory, Auxiliary->Client, LeaseFD, PageFileOffset, AuxiliaryOffset, AuxiliaryWritable);
            if (!AuxiliaryPage) {
              return std::nullopt;
            }
            Overlays.push_back(Mapping {
              .Base = GuestBase + OffsetInMapping,
              .Length = GuestPageSize,
              .Protection = Protection,
              .BackingBase = AuxiliaryOffset,
              .BusError = false,
              .MaximumProtection = MaximumProtection,
              .Shared = true,
              .FileSource = FileSourceInfo->FileSource,
              .FileOffset = PageFileOffset,
              .AuxiliaryReadBacking = std::move(AuxiliaryPage),
            });
            continue;
          }

          auto Page = AddressSpace.GetSharedFileBacking().AcquirePage(FileSourceInfo->FileSource, PageFileOffset,
                                                                      static_cast<std::uint32_t>(ValidBytes));
          if (!Page) {
            return std::nullopt;
          }
          if (GuestBaseFromBacking && OffsetInMapping == 0) {
            GuestBase = Page->HostAddress;
          }
          if (GuestBase > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping) {
            return Fail(EOVERFLOW);
          }
          Overlays.push_back(Mapping {
            .Base = GuestBase + OffsetInMapping,
            .Length = GuestPageSize,
            .Protection = Protection,
            .BackingBase = Page->HostAddress,
            .BackingOwner = Page->Owner,
            .BusError = false,
            .MaximumProtection = MaximumProtection,
            .Shared = true,
            .FileSource = FileSourceInfo->FileSource,
            .FileOffset = PageFileOffset,
            .SharedFileChunk = Page->Owner,
          });
        }

        const std::uint64_t BusErrorLength = GuestLength - FileAccessibleLength;
        if (BusErrorLength != 0) {
          if (FileOffset > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength ||
              GuestBase > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength) {
            return Fail(EOVERFLOW);
          }
          Overlays.push_back(Mapping {
            .Base = GuestBase + FileAccessibleLength,
            .Length = BusErrorLength,
            .Protection = Protection,
            .BackingBase = 0,
            .BusError = true,
            .MaximumProtection = MaximumProtection,
            .Shared = true,
            .FileSource = FileSourceInfo->FileSource,
            .FileOffset = FileOffset + FileAccessibleLength,
          });
        }
      } catch (const std::bad_alloc&) {
        return Fail(ENOMEM);
      } catch (const std::length_error&) {
        return Fail(ENOMEM);
      }

      if (GuestBase > std::numeric_limits<std::uint64_t>::max() - GuestLength) {
        return Fail(EOVERFLOW);
      }
      const std::uint64_t GuestEnd = GuestBase + GuestLength;

      std::vector<Mapping> ExistingMappings;
      const int CaptureResult = AddressSpace.CaptureMappings(ExistingMappings);
      if (CaptureResult != 0) {
        return Fail(CaptureResult < 0 && CaptureResult != std::numeric_limits<int>::min() ? -CaptureResult : ENOMEM);
      }
      if (!Replace) {
        for (const auto& Existing : ExistingMappings) {
          if (Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base) {
            return Fail(EOVERFLOW);
          }
          const std::uint64_t ExistingEnd = Existing.Base + Existing.Length;
          if (Existing.Base < GuestEnd && GuestBase < ExistingEnd) {
            return Fail(NoReplace ? EEXIST : ENOMEM);
          }
        }
      }

      FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
      const int PrepareResult = AddressSpace.PrepareOverlayMappings(ExistingMappings, Overlays, Prepared);
      if (PrepareResult != 0) {
        return Fail(PrepareResult < 0 ? -PrepareResult : EIO);
      }

      WasmAnonymousMapping Result;
      Result.GuestBase = GuestBase;
      Result.Length = GuestLength;
      Result.Prepared = std::move(Prepared);
      Result.MaximumProtection = MaximumProtection;
      return Result;
    }

    if (FileSourceInfo->FileSource->IsZeroDevice()) {
      const std::uint32_t MaximumProtection = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Execute |
                                              (FileSourceInfo->FileSource->IsWritable() ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0);
      // NOMMU rejects /dev/zero mmap, including MAP_SHARED. In the software
      // address space, model its zero-filled mapping with a real anonymous
      // shared backing instead of passing the device to host mmap.
      return PrepareWasmAnonymousMapping(AddressSpace, Address, Length, Protection, Fixed, NoReplace, true, GuestAddressLimit,
                                         AdditionalOccupiedRanges, MaximumProtection);
    }

    FileBacking = FEXCore::CPU::WasmGuestBacking::MapFile(FileSourceInfo->FileSource, FileOffset, GuestLength, true,
                                                          (Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0);
  } else {
    FileBacking = FEXCore::CPU::WasmGuestBacking::MapFile(FD, FileOffset, GuestLength, false,
                                                          (Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0);
  }
  if (!FileBacking) {
    return std::nullopt;
  }
  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> Backing = std::move(FileBacking->Backing);

  const std::uint64_t HostAccessibleLength = Shared ? FileBacking->FileAccessibleLength : GuestLength;
  if (FileBacking->DataOffset > Backing->Length() || HostAccessibleLength > Backing->Length() - FileBacking->DataOffset ||
      FileBacking->FileAccessibleLength > GuestLength || (FileBacking->FileAccessibleLength & (GuestPageSize - 1)) != 0 ||
      Backing->HostBase() > std::numeric_limits<std::uint64_t>::max() - FileBacking->DataOffset) {
    return Fail(EOVERFLOW);
  }
  const std::uint64_t HostBase = Backing->HostBase() + FileBacking->DataOffset;
  std::uint64_t GuestBase = ExactAddress ? Address : NeedsGuestPlacement ? *SelectedGuestAddress : HostBase;
  if (!ExactAddress && !NeedsGuestPlacement && (GuestBase & (GuestPageSize - 1)) != 0) {
    const std::uint64_t Padding = GuestPageSize - (GuestBase & (GuestPageSize - 1));
    if (GuestBase > std::numeric_limits<std::uint64_t>::max() - Padding) {
      return Fail(ENOMEM);
    }
    GuestBase += Padding;
  }

  const bool Replace = Fixed && !NoReplace;
  if (GuestLength > std::numeric_limits<std::uint64_t>::max() - GuestBase) {
    return Fail(EOVERFLOW);
  }
  const std::uint64_t GuestEnd = GuestBase + GuestLength;

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> ExistingMappings;
  const int CaptureResult = AddressSpace.CaptureMappings(ExistingMappings);
  if (CaptureResult != 0) {
    return Fail(CaptureResult < 0 && CaptureResult != std::numeric_limits<int>::min() ? -CaptureResult : ENOMEM);
  }
  if (!Replace) {
    for (const auto& Existing : ExistingMappings) {
      if (Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base) {
        return Fail(EOVERFLOW);
      }
      const std::uint64_t ExistingEnd = Existing.Base + Existing.Length;
      if (Existing.Base < GuestEnd && GuestBase < ExistingEnd) {
        return Fail(NoReplace ? EEXIST : ENOMEM);
      }
    }
  }

  using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
  std::array<Mapping, 2> Overlays {};
  std::size_t OverlayCount = 0;
  if (FileBacking->FileAccessibleLength != 0) {
    Overlays[OverlayCount++] = Mapping {
      .Base = GuestBase,
      .Length = FileBacking->FileAccessibleLength,
      .Protection = Protection,
      .BackingBase = HostBase,
      .BackingOwner = Backing,
      .BusError = false,
      .MaximumProtection = FileBacking->MaximumProtection,
      .Shared = Shared,
      .FileSource = FileBacking->FileSource,
      .FileOffset = FileOffset,
      .PrivateFileState = FileBacking->PrivateFileState,
      .PrivateFileImageOffset = 0,
    };
  }
  const std::uint64_t BusErrorLength = GuestLength - FileBacking->FileAccessibleLength;
  if (BusErrorLength != 0) {
    if (GuestBase > std::numeric_limits<std::uint64_t>::max() - FileBacking->FileAccessibleLength ||
        HostBase > std::numeric_limits<std::uint64_t>::max() - FileBacking->FileAccessibleLength) {
      return Fail(EOVERFLOW);
    }
    Overlays[OverlayCount++] = Mapping {
      .Base = GuestBase + FileBacking->FileAccessibleLength,
      .Length = BusErrorLength,
      // BusError mappings never dereference the backing, but keep a checked,
      // monotonic host address for metadata and snapshots.
      .Protection = Protection,
      .BackingBase = HostBase + FileBacking->FileAccessibleLength,
      .BackingOwner = Backing,
      .BusError = true,
      .MaximumProtection = FileBacking->MaximumProtection,
      .Shared = Shared,
      .FileSource = FileBacking->FileSource,
      .FileOffset = FileOffset + FileBacking->FileAccessibleLength,
      .PrivateFileState = FileBacking->PrivateFileState,
      .PrivateFileImageOffset = FileBacking->FileAccessibleLength,
    };
  }

  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  const std::span<const Mapping> OverlaySpan {Overlays.data(), OverlayCount};
  const int PrepareResult = AddressSpace.PrepareOverlayMappings(ExistingMappings, OverlaySpan, Prepared);
  if (PrepareResult != 0) {
    return Fail(PrepareResult < 0 ? -PrepareResult : EIO);
  }

  WasmAnonymousMapping Result;
  Result.GuestBase = GuestBase;
  Result.Length = GuestLength;
  Result.Backing = std::move(Backing);
  Result.Prepared = std::move(Prepared);
  Result.MaximumProtection = FileBacking->MaximumProtection;
  return Result;
}
} // namespace FEX::HLE
