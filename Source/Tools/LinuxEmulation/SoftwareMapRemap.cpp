// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Tools/LinuxEmulation/GuestRemap.h"
#include "Interface/Core/Runtime/SharedAnonymousBacking.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <utility>
#include <vector>

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
  constexpr std::uint64_t FirstMoveAddress32 = GuestPageSize;
  constexpr std::uint64_t FirstMoveAddress64 = std::uint64_t {1} << 32;

  struct GuestRange {
    std::uint64_t Begin;
    std::uint64_t End;
  };

  std::uint64_t ErrorResult(int Error) noexcept {
    return static_cast<std::uint64_t>(-Error);
  }

  bool RoundGuestLength(std::uint64_t Length, std::uint64_t& RoundedLength) noexcept {
    if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      return false;
    }
    RoundedLength = (Length + GuestPageMask) & ~GuestPageMask;
    return RoundedLength != 0;
  }

  bool RangeEnd(std::uint64_t Base, std::uint64_t Length, std::uint64_t& End) noexcept {
    if (Length > std::numeric_limits<std::uint64_t>::max() - Base) {
      return false;
    }
    End = Base + Length;
    return true;
  }

  bool AddRange(std::vector<GuestRange>& Ranges, std::uint64_t Base, std::uint64_t Length) {
    std::uint64_t End {};
    if (!RangeEnd(Base, Length, End)) {
      return false;
    }
    Ranges.push_back({Base, End});
    return true;
  }

  bool HasOverlap(const std::vector<GuestRange>& Ranges, std::uint64_t Begin, std::uint64_t End) noexcept {
    for (const GuestRange& Range : Ranges) {
      if (Range.Begin < End && Begin < Range.End) {
        return true;
      }
    }
    return false;
  }

  bool FindFirstFit(const std::vector<GuestRange>& Ranges, std::uint64_t Length, std::uint64_t Minimum, std::uint64_t Maximum,
                    std::uint64_t& Address) noexcept {
    if (Minimum >= Maximum || Length > Maximum - Minimum) {
      return false;
    }
    std::uint64_t Candidate = Minimum;
    for (const GuestRange& Range : Ranges) {
      if (Range.End <= Candidate) {
        continue;
      }

      if (Range.Begin >= Candidate && Length <= Range.Begin - Candidate) {
        Address = Candidate;
        return Length <= Maximum - Candidate;
      }

      if (Range.Begin < Candidate || Length > Range.Begin - Candidate) {
        if (Range.End > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
          return false;
        }
        Candidate = (Range.End + GuestPageMask) & ~GuestPageMask;
        if (Candidate >= Maximum || Length > Maximum - Candidate) {
          return false;
        }
      }
    }

    if (Candidate >= Maximum || Length > Maximum - Candidate) {
      return false;
    }
    Address = Candidate;
    return true;
  }

  bool AppendSlice(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output, const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Source,
                   std::uint64_t Begin, std::uint64_t End, std::uint64_t DestinationBase) {
    if (Begin >= End) {
      return true;
    }
    const std::uint64_t Delta = Begin - Source.Base;
    if (DestinationBase > std::numeric_limits<std::uint64_t>::max() - (End - Begin) ||
        (Source.FileSource && Source.FileOffset > std::numeric_limits<std::uint64_t>::max() - Delta) ||
        (Source.SharedAnonymousSource && Source.SharedAnonymousOffset > std::numeric_limits<std::uint64_t>::max() - Delta) ||
        (Source.PrivateFileState && Source.PrivateFileImageOffset > std::numeric_limits<std::uint64_t>::max() - Delta)) {
      return false;
    }
    if (Source.LazyUnbacked) {
      Output.push_back({.Base = DestinationBase,
                        .Length = End - Begin,
                        .Protection = Source.Protection,
                        .BackingBase = std::nullopt,
                        .BackingOwner = {},
                        .MaximumProtection = Source.MaximumProtection,
                        .Shared = Source.Shared,
                        .GrowDown = Source.GrowDown,
                        .WipeOnFork = Source.WipeOnFork,
                        .DontFork = Source.DontFork,
                        .LazyUnbacked = true});
      return true;
    }
    const std::uint64_t SourceBacking = Source.BackingBase.value_or(Source.Base);
    if (SourceBacking > std::numeric_limits<std::uint64_t>::max() - Delta) {
      return false;
    }
    Output.push_back({DestinationBase, End - Begin, Source.Protection, Source.BusError ? 0 : SourceBacking + Delta, Source.BackingOwner, Source.BusError,
                      Source.MaximumProtection, Source.Shared, Source.FileSource, Source.FileSource ? Source.FileOffset + Delta : 0,
                      Source.PrivateFileState, Source.PrivateFileState ? Source.PrivateFileImageOffset + Delta : 0, Source.SharedFileChunk,
                      Source.GrowDown, Source.SharedAnonymousSource,
                      Source.SharedAnonymousSource ? Source.SharedAnonymousOffset + Delta : 0, Source.WipeOnFork, Source.DontFork,
                      Source.AuxiliaryReadBacking});
    return true;
  }

  bool AppendZeroSlice(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                       const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Source, std::uint64_t Begin, std::uint64_t End,
                       std::uint64_t SourceBase, std::uint64_t ZeroHostBase, const std::shared_ptr<FEXCore::CPU::WasmGuestBacking>& ZeroBacking) {
    if (Begin >= End) {
      return true;
    }
    if (Begin < SourceBase) {
      return false;
    }
    const std::uint64_t Offset = Begin - SourceBase;
    if (ZeroHostBase > std::numeric_limits<std::uint64_t>::max() - Offset || Begin > std::numeric_limits<std::uint64_t>::max() - (End - Begin)) {
      return false;
    }
    Output.push_back({.Base = Begin, .Length = End - Begin, .Protection = Source.Protection,
                      .BackingBase = ZeroHostBase + Offset, .BackingOwner = ZeroBacking, .BusError = Source.BusError,
                      .MaximumProtection = Source.MaximumProtection, .Shared = Source.Shared, .GrowDown = Source.GrowDown,
                      .WipeOnFork = Source.WipeOnFork, .DontFork = Source.DontFork});
    return true;
  }

  int AppendFileBackedSlice(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                            const std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource>& FileSource, std::uint64_t FileOffset,
                            std::uint64_t Length, std::uint64_t DestinationBase, std::uint32_t Protection, std::uint32_t MaximumProtection) {
    if (Length == 0 || !FileSource) {
      return -EOPNOTSUPP;
    }
    if (DestinationBase > std::numeric_limits<std::uint64_t>::max() - Length) {
      return -EOVERFLOW;
    }
    errno = 0;
    auto FileBacking = FEXCore::CPU::WasmGuestBacking::MapFile(FileSource, FileOffset, Length, false, false);
    if (!FileBacking) {
      return -(errno > 0 ? errno : ENOMEM);
    }

    const std::uint64_t DataOffset = FileBacking->DataOffset;
    const std::uint64_t FileAccessibleLength = FileBacking->FileAccessibleLength;
    std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState> PrivateFileState = FileBacking->PrivateFileState;
    std::shared_ptr<FEXCore::CPU::WasmGuestBacking> Backing = std::move(FileBacking->Backing);
    if (!Backing || FileBacking->FileSource != FileSource || FileBacking->FileOffset != FileOffset || FileAccessibleLength > Length ||
        (FileAccessibleLength & GuestPageMask) != 0 || DataOffset > Backing->Length() || Length > Backing->Length() - DataOffset ||
        Backing->HostBase() > std::numeric_limits<std::uint64_t>::max() - DataOffset) {
      return -EIO;
    }
    if ((Protection & ~MaximumProtection) != 0 || (MaximumProtection & ~FileBacking->MaximumProtection) != 0) {
      return -EACCES;
    }

    const std::uint64_t HostBase = Backing->HostBase() + DataOffset;
    const std::shared_ptr<void> BackingOwner {Backing};
    if (FileAccessibleLength != 0) {
      Output.push_back({DestinationBase, FileAccessibleLength, Protection, HostBase, BackingOwner, false, MaximumProtection, false,
                        FileSource, FileOffset, PrivateFileState, 0});
    }
    const std::uint64_t BusErrorLength = Length - FileAccessibleLength;
    if (BusErrorLength != 0) {
      if (HostBase > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength ||
          FileOffset > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength) {
        return -EOVERFLOW;
      }
      Output.push_back({DestinationBase + FileAccessibleLength, BusErrorLength, Protection, HostBase + FileAccessibleLength, BackingOwner, true,
                        MaximumProtection, false, FileSource, FileOffset + FileAccessibleLength, PrivateFileState, FileAccessibleLength});
    }
    return 0;
  }

  int AppendSharedFileBackedTail(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                                 FEXCore::CPU::WasmGuestAddressSpace& AddressSpace,
                                 const std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource>& FileSource,
                                 std::uint64_t FileOffset, std::uint64_t Length, std::uint64_t DestinationBase,
                                 std::uint32_t Protection, std::uint32_t MaximumProtection) {
    if (Length == 0 || !FileSource || !FileSource->IsRegularFile()) {
      return -EOPNOTSUPP;
    }
    if ((FileOffset & GuestPageMask) != 0 || (Length & GuestPageMask) != 0 || (DestinationBase & GuestPageMask) != 0) {
      return -EINVAL;
    }
    if (DestinationBase > std::numeric_limits<std::uint64_t>::max() - Length ||
        FileOffset > std::numeric_limits<std::uint64_t>::max() - Length ||
        FileOffset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) ||
        Length > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - FileOffset) {
      return -EOVERFLOW;
    }
    if ((Protection & ~MaximumProtection) != 0) {
      return -EACCES;
    }

    struct stat FileInfo {};
    errno = 0;
    if (::fstat(FileSource->GetFileDescriptor(), &FileInfo) != 0) {
      const int Error = errno;
      return -(Error > 0 ? Error : EIO);
    }
    if (FileInfo.st_size < 0) {
      return -EIO;
    }
    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileInfo.st_size);
    if (FileSize > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      return -EOVERFLOW;
    }
    const std::uint64_t RoundedEOF = (FileSize + GuestPageMask) & ~GuestPageMask;
    const std::uint64_t FileAccessibleLength = FileOffset < RoundedEOF ? std::min(Length, RoundedEOF - FileOffset) : 0;

    try {
      for (std::uint64_t OffsetInTail = 0; OffsetInTail < FileAccessibleLength; OffsetInTail += GuestPageSize) {
        if (FileOffset > std::numeric_limits<std::uint64_t>::max() - OffsetInTail ||
            DestinationBase > std::numeric_limits<std::uint64_t>::max() - OffsetInTail) {
          return -EOVERFLOW;
        }
        const std::uint64_t PageFileOffset = FileOffset + OffsetInTail;
        const std::uint64_t ValidBytes = std::min<std::uint64_t>(GuestPageSize, FileSize - PageFileOffset);
        errno = 0;
        auto Page = AddressSpace.GetSharedFileBacking().AcquirePage(FileSource, PageFileOffset, static_cast<std::uint32_t>(ValidBytes));
        if (!Page) {
          const int Error = errno;
          return -(Error > 0 ? Error : ENOMEM);
        }
        Output.push_back(FEXCore::CPU::WasmGuestAddressSpace::Mapping {
          .Base = DestinationBase + OffsetInTail,
          .Length = GuestPageSize,
          .Protection = Protection,
          .BackingBase = Page->HostAddress,
          .BackingOwner = Page->Owner,
          .MaximumProtection = MaximumProtection,
          .Shared = true,
          .FileSource = FileSource,
          .FileOffset = PageFileOffset,
          .SharedFileChunk = Page->Owner,
        });
      }

      const std::uint64_t BusErrorLength = Length - FileAccessibleLength;
      if (BusErrorLength != 0) {
        if (FileOffset > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength ||
            DestinationBase > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength) {
          return -EOVERFLOW;
        }
        Output.push_back(FEXCore::CPU::WasmGuestAddressSpace::Mapping {
          .Base = DestinationBase + FileAccessibleLength,
          .Length = BusErrorLength,
          .Protection = Protection,
          .BackingBase = 0,
          .BusError = true,
          .MaximumProtection = MaximumProtection,
          .Shared = true,
          .FileSource = FileSource,
          .FileOffset = FileOffset + FileAccessibleLength,
        });
      }
    } catch (const std::bad_alloc&) {
      return -ENOMEM;
    } catch (const std::length_error&) {
      return -ENOMEM;
    }
    return 0;
  }

  int AppendSharedAnonymousTail(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                                const std::shared_ptr<const FEXCore::CPU::WasmGuestSharedAnonymousSource>& Source,
                                std::uint64_t SourceOffset, std::uint64_t Length, std::uint64_t DestinationBase,
                                std::uint32_t Protection, std::uint32_t MaximumProtection) {
    if (!Source || Length == 0) {
      return -EOPNOTSUPP;
    }
    if (DestinationBase > std::numeric_limits<std::uint64_t>::max() - Length ||
        SourceOffset > std::numeric_limits<std::uint64_t>::max() - Length) {
      return -EOVERFLOW;
    }
    if ((Protection & ~MaximumProtection) != 0) {
      return -EACCES;
    }

    const std::uint64_t ObjectSize = Source->Size();
    const std::uint64_t BackedLength = SourceOffset < ObjectSize ? std::min(Length, ObjectSize - SourceOffset) : 0;
    const std::shared_ptr<void> BackingOwner = Source->BackingOwner();
    if (BackedLength != 0) {
      if (SourceOffset > std::numeric_limits<std::uint64_t>::max() - Source->HostBase()) {
        return -EOVERFLOW;
      }
      Output.push_back(FEXCore::CPU::WasmGuestAddressSpace::Mapping {
        .Base = DestinationBase,
        .Length = BackedLength,
        .Protection = Protection,
        .BackingBase = Source->HostBase() + SourceOffset,
        .BackingOwner = BackingOwner,
        .MaximumProtection = MaximumProtection,
        .Shared = true,
        .SharedAnonymousSource = Source,
        .SharedAnonymousOffset = SourceOffset,
      });
    }

    const std::uint64_t BusErrorLength = Length - BackedLength;
    if (BusErrorLength != 0) {
      if (SourceOffset > std::numeric_limits<std::uint64_t>::max() - BackedLength ||
          DestinationBase > std::numeric_limits<std::uint64_t>::max() - BackedLength) {
        return -EOVERFLOW;
      }
      Output.push_back(FEXCore::CPU::WasmGuestAddressSpace::Mapping {
        .Base = DestinationBase + BackedLength,
        .Length = BusErrorLength,
        .Protection = Protection,
        .BackingBase = 0,
        .BackingOwner = BackingOwner,
        .BusError = true,
        .MaximumProtection = MaximumProtection,
        .Shared = true,
        .SharedAnonymousSource = Source,
        .SharedAnonymousOffset = SourceOffset + BackedLength,
      });
    }
    return 0;
  }

  int AppendReloadedFileSlice(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                              const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Source, std::uint64_t Begin, std::uint64_t End) {
    if (Begin >= End || Begin < Source.Base || !Source.FileSource) {
      return -EOPNOTSUPP;
    }

    const std::uint64_t Delta = Begin - Source.Base;
    if (Source.FileOffset > std::numeric_limits<std::uint64_t>::max() - Delta) {
      return -EOVERFLOW;
    }
    const auto First = Output.size();
    const int Result = AppendFileBackedSlice(Output, Source.FileSource, Source.FileOffset + Delta, End - Begin, Begin,
                                            Source.Protection, Source.MaximumProtection);
    for (auto Index = First; Index < Output.size(); ++Index) {
      Output[Index].DontFork = Source.DontFork;
    }
    return Result;
  }

  bool AppendOutsideCuts(std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Output,
                         const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping, const std::vector<GuestRange>& Cuts) {
    std::uint64_t Cursor = Mapping.Base;
    const std::uint64_t End = Mapping.Base + Mapping.Length;
    for (const GuestRange& Cut : Cuts) {
      if (Cut.End <= Cursor || Cut.Begin >= End) {
        continue;
      }
      const std::uint64_t SliceEnd = std::min(Cut.Begin, End);
      if (!AppendSlice(Output, Mapping, Cursor, SliceEnd, Cursor)) {
        return false;
      }
      Cursor = std::max(Cursor, std::min(Cut.End, End));
      if (Cursor == End) {
        return true;
      }
    }
    return AppendSlice(Output, Mapping, Cursor, End, Cursor);
  }

  bool SourceRangeIsMapped(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Begin,
                           std::uint64_t End, std::uint64_t RetainedEnd, std::uint32_t ExpectedProtection,
                           bool AllowMixedPolicy, bool& WipeOnFork, bool& DontFork) noexcept {
    std::uint64_t Cursor = Begin;
    for (const auto& Mapping : Mappings) {
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor || Mapping.Protection != ExpectedProtection) {
        return false;
      }
      if (Cursor == Begin) {
        WipeOnFork = Mapping.WipeOnFork;
        DontFork = Mapping.DontFork;
      } else if (!AllowMixedPolicy && Cursor < RetainedEnd && (Mapping.WipeOnFork != WipeOnFork || Mapping.DontFork != DontFork)) {
        // For a resize, crossing a fork-policy boundary is only allowed in
        // the discarded part of a shrink. A fixed move can preserve slices.
        return false;
      }
      Cursor = std::min(End, MappingEnd);
      if (Cursor == End) {
        return true;
      }
    }
    return false;
  }

  std::uint32_t ProtectionBits(const VMATracking::VMAEntry& VMA) noexcept {
    std::uint32_t Result {};
    if (VMA.Prot.Readable) {
      Result |= FEXCore::CPU::WasmGuestAddressSpace::Read;
    }
    if (VMA.Prot.Writable) {
      Result |= FEXCore::CPU::WasmGuestAddressSpace::Write;
    }
    if (VMA.Prot.Executable) {
      Result |= FEXCore::CPU::WasmGuestAddressSpace::Execute;
    }
    return Result;
  }

  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> AllocateAlignedTail(std::uint64_t Length, std::uint64_t& HostBase) noexcept {
    std::uint64_t AllocationLength = Length;
    if (Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      return {};
    }
    AllocationLength += GuestPageMask;

    auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(AllocationLength);
    if (!Backing) {
      return {};
    }

    const std::uint64_t Unaligned = Backing->HostBase();
    const std::uint64_t Offset = (GuestPageSize - (Unaligned & GuestPageMask)) & GuestPageMask;
    if (Unaligned > std::numeric_limits<std::uint64_t>::max() - Offset || Offset > Backing->Length() || Length > Backing->Length() - Offset) {
      return {};
    }
    HostBase = Unaligned + Offset;
    return Backing;
  }
} // namespace

std::uint64_t WasmRemapGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                   std::uint64_t OldAddress, std::uint64_t OldLength, std::uint64_t NewLength, std::int32_t Flags,
                                   std::uint64_t NewAddress, std::uint64_t GuestAddressLimit) {
  constexpr std::uint32_t KnownFlags = MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP;
  const auto UnsignedFlags = static_cast<std::uint32_t>(Flags);
  const bool Fixed = (UnsignedFlags & MREMAP_FIXED) != 0;
  const bool MayMove = (UnsignedFlags & MREMAP_MAYMOVE) != 0;
  const bool DontUnmap = (UnsignedFlags & MREMAP_DONTUNMAP) != 0;
  const bool ZeroLengthAlias = OldLength == 0;
  if ((UnsignedFlags & ~KnownFlags) != 0 || (Fixed && !MayMove)) {
    return ErrorResult(EINVAL);
  }
  if (Context == nullptr || Handler == nullptr || Thread == nullptr || (OldAddress & GuestPageMask) != 0 ||
      (Fixed && (NewAddress & GuestPageMask) != 0)) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t RoundedOldLength {};
  std::uint64_t RoundedNewLength {};
  if ((!ZeroLengthAlias && !RoundGuestLength(OldLength, RoundedOldLength)) || !RoundGuestLength(NewLength, RoundedNewLength)) {
    return ErrorResult(EINVAL);
  }
  if (GuestAddressLimit == 0 || GuestAddressLimit > SyscallHandler::TASK_MAX_64BIT) {
    return ErrorResult(EINVAL);
  }
  const std::uint64_t TaskMaximum = GuestAddressLimit;
  const std::uint64_t FirstMoveAddress = TaskMaximum <= (std::uint64_t {1} << 32) ? FirstMoveAddress32 : FirstMoveAddress64;
  std::uint64_t OldEnd {};
  if (!RangeEnd(OldAddress, RoundedOldLength, OldEnd) || OldEnd > TaskMaximum) {
    return ErrorResult(EINVAL);
  }
  if (Fixed) {
    if (RoundedNewLength > TaskMaximum || NewAddress > TaskMaximum - RoundedNewLength) {
      return ErrorResult(EINVAL);
    }
    std::uint64_t RequestedTargetEnd {};
    if (!RangeEnd(NewAddress, RoundedNewLength, RequestedTargetEnd) ||
        (!ZeroLengthAlias && NewAddress < OldEnd && OldAddress < RequestedTargetEnd)) {
      return ErrorResult(EINVAL);
    }
  }
  if (DontUnmap && (!MayMove || RoundedOldLength != RoundedNewLength)) {
    return ErrorResult(EINVAL);
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace {};
  try {
    AddressSpace = &ContextImpl->GetWasmAddressSpace();
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  }

  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  bool PendingResourceDeletion {};
  if (!Fixed && !DontUnmap && RoundedNewLength < RoundedOldLength) {
    const std::uint64_t TailAddress = OldAddress + RoundedNewLength;
    const std::uint64_t TailLength = OldEnd - TailAddress;
    {
      auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
      if (Handler->VMATracking.FindVMAEntry(OldAddress) == Handler->VMATracking.VMAs.end()) {
        return ErrorResult(EFAULT);
      }
      {
        FEXCore::CPU::WasmGuestMemoryGuard Guard;
        using CheckKind = FEXCore::CPU::WasmGuestAddressSpace::CheckKind;
        if (AddressSpace->CheckLocked(OldAddress, 1, 0, Guard).Kind == CheckKind::Unmapped) {
          return ErrorResult(EFAULT);
        }
      }

      // Linux validates the starting VMA, then unmaps just the discarded
      // suffix. The retained pages and the tail may span separate VMAs or holes.
      const int PrepareResult = AddressSpace->PrepareUnmap(TailAddress, TailLength, Prepared);
      if (PrepareResult != 0) {
        return static_cast<std::uint64_t>(PrepareResult);
      }
      Handler->TrackMunmap(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(TailAddress)), TailLength);
      PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
      const int PublishResult = AddressSpace->PublishMappings(std::move(Prepared));
      if (PublishResult != 0) {
        ERROR_AND_DIE_FMT("Wasm mremap shrink lost its prepared address-space owner after VMA tracking committed");
      }
    }
    Handler->InvalidateCodeRangeIfNecessary(Thread, TailAddress, TailLength, PendingResourceDeletion);
    return OldAddress;
  }

  std::uint64_t TargetAddress {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    const auto SourceVMA = Handler->VMATracking.FindVMAEntry(OldAddress);
    if (SourceVMA == Handler->VMATracking.VMAs.end() || SourceVMA->first > OldAddress) {
      return ErrorResult(EFAULT);
    }
    const auto& VMA = SourceVMA->second;
    const std::uint64_t SourceVMAOffset = OldAddress - SourceVMA->first;
    if ((ZeroLengthAlias && SourceVMAOffset >= VMA.Length) || SourceVMAOffset > VMA.Length) {
      return ErrorResult(EFAULT);
    }
    if (ZeroLengthAlias && !VMA.Flags.Shared) {
      return ErrorResult(EINVAL);
    }
    if (VMA.Offset > std::numeric_limits<std::uint64_t>::max() - SourceVMAOffset) {
      return ErrorResult(EOVERFLOW);
    }

    const std::uint32_t SourceProtection = ProtectionBits(VMA);
    std::uint64_t CoveredEnd {};
    if (!RangeEnd(SourceVMA->first, VMA.Length, CoveredEnd)) {
      return ErrorResult(EFAULT);
    }
    std::uint64_t ExpectedNextOffset = VMA.Offset;
    if (VMA.Resource != nullptr) {
      if (ExpectedNextOffset > std::numeric_limits<std::uint64_t>::max() - VMA.Length) {
        return ErrorResult(EOVERFLOW);
      }
      ExpectedNextOffset += VMA.Length;
    }

    for (auto It = std::next(SourceVMA);
         It != Handler->VMATracking.VMAs.end() &&
         (ZeroLengthAlias ? (CoveredEnd - OldAddress) < RoundedNewLength : CoveredEnd < OldEnd);
         ++It) {
      const auto& Next = It->second;
      if (It->first != CoveredEnd || Next.Length == 0) {
        break;
      }
      std::uint64_t NextEnd {};
      if (!RangeEnd(It->first, Next.Length, NextEnd)) {
        return ErrorResult(EFAULT);
      }
      if (Next.Resource != VMA.Resource || Next.Flags.Shared != VMA.Flags.Shared ||
          Next.Flags.GrowDown != VMA.Flags.GrowDown || ProtectionBits(Next) != SourceProtection) {
        break;
      }
      if (VMA.Resource != nullptr) {
        if (Next.Offset != ExpectedNextOffset) {
          break;
        }
        if (Next.Offset > std::numeric_limits<std::uint64_t>::max() - Next.Length) {
          return ErrorResult(EOVERFLOW);
        }
        ExpectedNextOffset = Next.Offset + Next.Length;
      }
      CoveredEnd = NextEnd;
    }

    if (!ZeroLengthAlias && CoveredEnd < OldEnd) {
      return ErrorResult(EFAULT);
    }

    std::uint64_t SourceRangeLength = RoundedOldLength;
    if (ZeroLengthAlias) {
      // A zero-length mremap aliases the backing at OldAddress. The original
      // contiguous compatible VMA run bounds which bytes can be copied directly;
      // a regular shared file may continue past that window using its file offset below.
      SourceRangeLength = std::min(RoundedNewLength, CoveredEnd - OldAddress);
    }
    std::uint64_t SourceRangeEnd {};
    if (!RangeEnd(OldAddress, SourceRangeLength, SourceRangeEnd) || SourceRangeEnd > TaskMaximum) {
      return ErrorResult(EINVAL);
    }
    const bool NeedsSourceMetadata = ZeroLengthAlias || DontUnmap || RoundedNewLength > RoundedOldLength;

    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
    const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
    if (CaptureResult != 0) {
      return static_cast<std::uint64_t>(CaptureResult);
    }
    bool SourceWipeOnFork {};
    bool SourceDontFork {};
    const std::uint64_t RetainedEnd = OldAddress + std::min(SourceRangeLength, RoundedNewLength);
    const bool AllowMixedForkPolicy = Fixed && RoundedNewLength == RoundedOldLength;
    if (!SourceRangeIsMapped(CurrentMappings, OldAddress, SourceRangeEnd, RetainedEnd, SourceProtection, AllowMixedForkPolicy,
                             SourceWipeOnFork, SourceDontFork)) {
      return ErrorResult(EFAULT);
    }
    bool HasFileSource = false;
    bool HasAnonymousSource = false;
    bool HasSharedAnonymousSource = false;
    std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> SourceFileSource;
    std::uint64_t SourceFileOffsetAtAddress {};
    std::shared_ptr<const FEXCore::CPU::WasmGuestSharedAnonymousSource> SourceSharedAnonymousSource;
    std::uint64_t SourceSharedAnonymousOffsetAtAddress {};
    std::uint64_t ExpectedSharedAnonymousOffset {};
    std::uint32_t SourceMaximumProtection =
      FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write | FEXCore::CPU::WasmGuestAddressSpace::Execute;
    const bool SharedFileGrowth = !ZeroLengthAlias && !DontUnmap && RoundedNewLength > RoundedOldLength && VMA.Flags.Shared;
    const bool SharedDontUnmap = DontUnmap && VMA.Flags.Shared;
    const bool SpecialAnonymousResource =
      VMA.Resource && VMA.Resource->Iterator->first.dev == FEX::HLE::VMATracking::SpecialDev::Anon;
    if (NeedsSourceMetadata) {
      bool HasAuxiliarySource = false;
      bool AllSourceSlicesAreAuxiliary = true;
      bool HasWritableAuxiliarySource = false;
      for (const auto& Mapping : CurrentMappings) {
        const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
        if (Mapping.Base >= SourceRangeEnd || MappingEnd <= OldAddress) {
          continue;
        }
        if (Mapping.AuxiliaryReadBacking) {
          HasAuxiliarySource = true;
          HasWritableAuxiliarySource |= Mapping.AuxiliaryReadBacking->IsWritable() || !Mapping.FileSource ||
                                        !Mapping.FileSource->IsRegularFile();
        } else {
          AllSourceSlicesAreAuxiliary = false;
        }
        if (Mapping.Shared != (ZeroLengthAlias || SharedFileGrowth || SharedDontUnmap)) {
          return ErrorResult(EOPNOTSUPP);
        }
        if (Mapping.FileSource) {
          HasFileSource = true;
          if (HasAnonymousSource || (SourceFileSource && SourceFileSource != Mapping.FileSource)) {
            return ErrorResult(EOPNOTSUPP);
          }
          if (!SourceFileSource) {
            SourceFileSource = Mapping.FileSource;
            SourceMaximumProtection = Mapping.MaximumProtection;
            if (VMA.Offset > std::numeric_limits<std::uint64_t>::max() - SourceVMAOffset) {
              return ErrorResult(EOVERFLOW);
            }
            SourceFileOffsetAtAddress = VMA.Offset + SourceVMAOffset;
          }
          const std::uint64_t OverlapBegin = std::max(Mapping.Base, OldAddress);
          const std::uint64_t MappingDelta = OverlapBegin - Mapping.Base;
          const std::uint64_t VMAOffsetDelta = OverlapBegin - SourceVMA->first;
          if (VMAOffsetDelta > std::numeric_limits<std::uint64_t>::max() - VMA.Offset) {
            return ErrorResult(EOVERFLOW);
          }
          const std::uint64_t VMAOffsetAtOverlap = VMA.Offset + VMAOffsetDelta;
          if (Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - MappingDelta ||
              Mapping.FileOffset + MappingDelta != VMAOffsetAtOverlap || Mapping.MaximumProtection != SourceMaximumProtection) {
            return ErrorResult(EFAULT);
          }
        } else {
          if (HasFileSource) {
            return ErrorResult(EOPNOTSUPP);
          }
          if (Mapping.Shared) {
            if (!Mapping.SharedAnonymousSource || (HasAnonymousSource && !HasSharedAnonymousSource)) {
              return ErrorResult(ZeroLengthAlias && VMA.Resource == nullptr ? EINVAL : EOPNOTSUPP);
            }
            const std::uint64_t OverlapBegin = std::max(Mapping.Base, OldAddress);
            const std::uint64_t OverlapEnd = std::min(MappingEnd, SourceRangeEnd);
            const std::uint64_t MappingDelta = OverlapBegin - Mapping.Base;
            if (Mapping.SharedAnonymousOffset > std::numeric_limits<std::uint64_t>::max() - MappingDelta) {
              return ErrorResult(EOVERFLOW);
            }
            const std::uint64_t SourceOffset = Mapping.SharedAnonymousOffset + MappingDelta;
            if (HasSharedAnonymousSource) {
              if (SourceSharedAnonymousSource != Mapping.SharedAnonymousSource || SourceOffset != ExpectedSharedAnonymousOffset) {
                return ErrorResult(EFAULT);
              }
            } else {
              SourceSharedAnonymousSource = Mapping.SharedAnonymousSource;
              SourceSharedAnonymousOffsetAtAddress = SourceOffset;
              HasSharedAnonymousSource = true;
            }
            if (OverlapEnd < OverlapBegin || OverlapEnd - OverlapBegin > std::numeric_limits<std::uint64_t>::max() - SourceOffset) {
              return ErrorResult(EOVERFLOW);
            }
            ExpectedSharedAnonymousOffset = SourceOffset + (OverlapEnd - OverlapBegin);
          } else if (HasSharedAnonymousSource) {
            return ErrorResult(EOPNOTSUPP);
          }
          if (HasAnonymousSource && Mapping.MaximumProtection != SourceMaximumProtection) {
            return ErrorResult(EFAULT);
          }
          SourceMaximumProtection = Mapping.MaximumProtection;
          HasAnonymousSource = true;
        }
      }
      if (HasAuxiliarySource &&
          !(((ZeroLengthAlias && !DontUnmap && RoundedNewLength <= SourceRangeLength) || SharedDontUnmap) &&
            AllSourceSlicesAreAuxiliary && !HasWritableAuxiliarySource)) {
        // Zero-size aliases and shared DONTUNMAP reuse existing read-only
        // verified pages; other auxiliary operations need new backing or copy.
        return ErrorResult(EOPNOTSUPP);
      }
      const bool SharedAnonymousDontUnmap = SharedDontUnmap && HasSharedAnonymousSource && !HasFileSource &&
                                            (!VMA.Resource || SpecialAnonymousResource);
      const bool SharedFileDontUnmap = SharedDontUnmap && HasFileSource && !HasAnonymousSource && SourceFileSource &&
                                       SourceFileSource->IsRegularFile();
      if ((HasFileSource && HasAnonymousSource) ||
          (!ZeroLengthAlias && VMA.Resource != nullptr && !HasFileSource && !SharedAnonymousDontUnmap && !HasSharedAnonymousSource)) {
        return ErrorResult(EOPNOTSUPP);
      }
      if (SharedDontUnmap && !SharedAnonymousDontUnmap && !SharedFileDontUnmap) {
        return ErrorResult(EOPNOTSUPP);
      }
      if (SharedFileGrowth && ((HasFileSource && (HasAnonymousSource || !SourceFileSource)) ||
                               (!HasFileSource && !HasSharedAnonymousSource))) {
        return ErrorResult(EOPNOTSUPP);
      }
      if (ZeroLengthAlias && RoundedNewLength > SourceRangeLength &&
          (!HasSharedAnonymousSource &&
           (!HasFileSource || HasAnonymousSource || !SourceFileSource || !SourceFileSource->IsRegularFile()))) {
        return ErrorResult(EOPNOTSUPP);
      }
    }

    std::vector<GuestRange> Occupied;
    std::vector<GuestRange> Cuts;
    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> NewMappings;
    try {
      Occupied.reserve(Handler->VMATracking.VMAs.size() + CurrentMappings.size());
      for (const auto& [Base, Entry] : Handler->VMATracking.VMAs) {
        if (!AddRange(Occupied, Base, Entry.Length)) {
          return ErrorResult(EFAULT);
        }
      }
      for (const auto& Mapping : CurrentMappings) {
        if (!AddRange(Occupied, Mapping.Base, Mapping.Length)) {
          return ErrorResult(EFAULT);
        }
      }
      std::sort(Occupied.begin(), Occupied.end(),
                [](const GuestRange& A, const GuestRange& B) { return A.Begin < B.Begin || (A.Begin == B.Begin && A.End < B.End); });
      NewMappings.reserve(CurrentMappings.size() + 4);
      Cuts.reserve(2);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    if (Fixed) {
      TargetAddress = NewAddress;
      std::uint64_t TargetEnd {};
      if (!RangeEnd(TargetAddress, RoundedNewLength, TargetEnd) || TargetEnd > TaskMaximum ||
          (TargetAddress < SourceRangeEnd && OldAddress < TargetEnd)) {
        return ErrorResult(EINVAL);
      }
    } else if (ZeroLengthAlias) {
      if (!MayMove) {
        return ErrorResult(ENOMEM);
      }
      if (!FindFirstFit(Occupied, RoundedNewLength, FirstMoveAddress, TaskMaximum, TargetAddress)) {
        return ErrorResult(ENOMEM);
      }
    } else if (DontUnmap) {
      if (!FindFirstFit(Occupied, RoundedNewLength, FirstMoveAddress, TaskMaximum, TargetAddress)) {
        return ErrorResult(ENOMEM);
      }
    } else {
      TargetAddress = OldAddress;
      std::uint64_t TargetEnd {};
      const bool AddressFits = RangeEnd(TargetAddress, RoundedNewLength, TargetEnd) && TargetEnd <= TaskMaximum;
      const bool CanGrowInPlace = RoundedNewLength <= RoundedOldLength || (AddressFits && !HasOverlap(Occupied, OldEnd, TargetEnd));
      if (!CanGrowInPlace) {
        if (!MayMove) {
          return ErrorResult(ENOMEM);
        }
        if (!FindFirstFit(Occupied, RoundedNewLength, FirstMoveAddress, TaskMaximum, TargetAddress)) {
          return ErrorResult(ENOMEM);
        }
        if (!RangeEnd(TargetAddress, RoundedNewLength, TargetEnd) || TargetEnd > TaskMaximum) {
          return ErrorResult(ENOMEM);
        }
      }
    }

    std::uint64_t TargetEnd {};
    if (!RangeEnd(TargetAddress, RoundedNewLength, TargetEnd) || TargetEnd > TaskMaximum) {
      return ErrorResult((UnsignedFlags & MREMAP_FIXED) != 0 ? EINVAL : ENOMEM);
    }
    if (!Fixed && TargetAddress != OldAddress && HasOverlap(Occupied, TargetAddress, TargetEnd)) {
      return ErrorResult(ENOMEM);
    }

    const std::uint64_t CopyLength = ZeroLengthAlias ? SourceRangeLength : std::min(RoundedOldLength, RoundedNewLength);
    std::uint64_t CopyEnd {};
    if (!RangeEnd(OldAddress, CopyLength, CopyEnd)) {
      return ErrorResult(EINVAL);
    }
    Cuts.push_back({OldAddress, OldEnd});
    if (Fixed) {
      Cuts.push_back({TargetAddress, TargetEnd});
      std::sort(Cuts.begin(), Cuts.end(), [](const GuestRange& A, const GuestRange& B) { return A.Begin < B.Begin; });
    }

    try {
      for (const auto& Mapping : CurrentMappings) {
        if (!AppendOutsideCuts(NewMappings, Mapping, Cuts)) {
          return ErrorResult(EFAULT);
        }
      }

      for (const auto& Mapping : CurrentMappings) {
        const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
        const std::uint64_t Begin = std::max(Mapping.Base, OldAddress);
        const std::uint64_t End = std::min(MappingEnd, CopyEnd);
        if (Begin >= End) {
          continue;
        }
        if (Mapping.Protection != SourceProtection || !AppendSlice(NewMappings, Mapping, Begin, End, TargetAddress + (Begin - OldAddress))) {
          return ErrorResult(EFAULT);
        }
      }
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    if (DontUnmap && SharedDontUnmap) {
      try {
        for (const auto& Mapping : CurrentMappings) {
          const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
          const std::uint64_t Begin = std::max(Mapping.Base, OldAddress);
          const std::uint64_t End = std::min(MappingEnd, OldEnd);
          if (Begin >= End) {
            continue;
          }
          if (Mapping.Protection != SourceProtection || !AppendSlice(NewMappings, Mapping, Begin, End, Begin)) {
            return ErrorResult(EFAULT);
          }
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    } else if (DontUnmap && HasFileSource) {
      try {
        for (const auto& Mapping : CurrentMappings) {
          const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
          const std::uint64_t Begin = std::max(Mapping.Base, OldAddress);
          const std::uint64_t End = std::min(MappingEnd, OldEnd);
          if (Begin >= End) {
            continue;
          }
          const int ReloadResult = AppendReloadedFileSlice(NewMappings, Mapping, Begin, End);
          if (ReloadResult != 0) {
            return ErrorResult(-ReloadResult);
          }
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    } else if (DontUnmap && SourceProtection == 0 && !VMA.Flags.Shared) {
      try {
        for (const auto& Mapping : CurrentMappings) {
          const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
          const std::uint64_t Begin = std::max(Mapping.Base, OldAddress);
          const std::uint64_t End = std::min(MappingEnd, OldEnd);
          if (Begin >= End) {
            continue;
          }
          if (Mapping.Protection != SourceProtection) {
            return ErrorResult(EFAULT);
          }
          NewMappings.push_back({.Base = Begin,
                                 .Length = End - Begin,
                                 .Protection = 0,
                                 .BackingBase = std::nullopt,
                                 .BackingOwner = {},
                                 .BusError = Mapping.BusError,
                                 .MaximumProtection = Mapping.MaximumProtection,
                                 .Shared = false,
                                 .GrowDown = Mapping.GrowDown,
                                 .WipeOnFork = Mapping.WipeOnFork,
                                 .DontFork = Mapping.DontFork,
                                 .LazyUnbacked = true});
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    } else if (DontUnmap) {
      std::uint64_t ZeroHostBase {};
      std::shared_ptr<FEXCore::CPU::WasmGuestBacking> ZeroBacking = AllocateAlignedTail(RoundedOldLength, ZeroHostBase);
      if (!ZeroBacking) {
        return ErrorResult(ENOMEM);
      }
      try {
        for (const auto& Mapping : CurrentMappings) {
          const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
          const std::uint64_t Begin = std::max(Mapping.Base, OldAddress);
          const std::uint64_t End = std::min(MappingEnd, OldEnd);
          if (Begin >= End) {
            continue;
          }
          if (Mapping.Protection != SourceProtection || !AppendZeroSlice(NewMappings, Mapping, Begin, End, OldAddress, ZeroHostBase, ZeroBacking)) {
            return ErrorResult(EFAULT);
          }
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    }

    if (RoundedNewLength > CopyLength) {
      const auto FirstTail = NewMappings.size();
      const std::uint64_t TailLength = RoundedNewLength - CopyLength;
      if (HasFileSource) {
        if (SourceFileOffsetAtAddress > std::numeric_limits<std::uint64_t>::max() - CopyLength) {
          return ErrorResult(EOVERFLOW);
        }
        const std::uint64_t TailFileOffset = SourceFileOffsetAtAddress + CopyLength;
        int FileTailResult {};
        try {
          if (SharedFileGrowth || ZeroLengthAlias) {
            FileTailResult = AppendSharedFileBackedTail(NewMappings, *AddressSpace, SourceFileSource, TailFileOffset, TailLength,
                                                       TargetAddress + CopyLength, SourceProtection, SourceMaximumProtection);
          } else {
            FileTailResult = AppendFileBackedSlice(NewMappings, SourceFileSource, TailFileOffset, TailLength,
                                                   TargetAddress + CopyLength, SourceProtection, SourceMaximumProtection);
          }
        } catch (const std::bad_alloc&) {
          return ErrorResult(ENOMEM);
        } catch (const std::length_error&) {
          return ErrorResult(ENOMEM);
        }
        if (FileTailResult != 0) {
          return ErrorResult(-FileTailResult);
        }
      } else if (HasSharedAnonymousSource) {
        if (SourceSharedAnonymousOffsetAtAddress > std::numeric_limits<std::uint64_t>::max() - CopyLength) {
          return ErrorResult(EOVERFLOW);
        }
        int AnonymousTailResult {};
        try {
          AnonymousTailResult = AppendSharedAnonymousTail(NewMappings, SourceSharedAnonymousSource,
                                                          SourceSharedAnonymousOffsetAtAddress + CopyLength, TailLength,
                                                          TargetAddress + CopyLength, SourceProtection, SourceMaximumProtection);
        } catch (const std::bad_alloc&) {
          return ErrorResult(ENOMEM);
        } catch (const std::length_error&) {
          return ErrorResult(ENOMEM);
        }
        if (AnonymousTailResult != 0) {
          return ErrorResult(-AnonymousTailResult);
        }
      } else if (SourceProtection == 0 && !VMA.Flags.Shared) {
        try {
          NewMappings.push_back({
            .Base = TargetAddress + CopyLength,
            .Length = TailLength,
            .Protection = 0,
            .BackingBase = std::nullopt,
            .BackingOwner = {},
            .MaximumProtection = SourceMaximumProtection,
            .Shared = false,
            .GrowDown = VMA.Flags.GrowDown,
            .WipeOnFork = SourceWipeOnFork,
            .LazyUnbacked = true,
          });
        } catch (const std::bad_alloc&) {
          return ErrorResult(ENOMEM);
        } catch (const std::length_error&) {
          return ErrorResult(ENOMEM);
        }
      } else {
        std::uint64_t TailHostBase {};
        std::shared_ptr<FEXCore::CPU::WasmGuestBacking> TailBacking = AllocateAlignedTail(TailLength, TailHostBase);
        if (!TailBacking) {
          return ErrorResult(ENOMEM);
        }
        try {
          NewMappings.push_back({
            .Base = TargetAddress + CopyLength,
            .Length = TailLength,
            .Protection = SourceProtection,
            .BackingBase = TailHostBase,
            .BackingOwner = std::shared_ptr<void> {TailBacking},
            .MaximumProtection = SourceMaximumProtection,
            .Shared = VMA.Flags.Shared,
            .GrowDown = VMA.Flags.GrowDown,
            .WipeOnFork = SourceWipeOnFork,
          });
        } catch (const std::bad_alloc&) {
          return ErrorResult(ENOMEM);
        } catch (const std::length_error&) {
          return ErrorResult(ENOMEM);
        }
      }
      for (auto Index = FirstTail; Index < NewMappings.size(); ++Index) {
        NewMappings[Index].DontFork = SourceDontFork;
      }
    }

    std::sort(NewMappings.begin(), NewMappings.end(), [](const auto& A, const auto& B) { return A.Base < B.Base; });
    const int PrepareResult = AddressSpace->PrepareMappings(NewMappings, Prepared);
    if (PrepareResult != 0) {
      return static_cast<std::uint64_t>(PrepareResult);
    }

    Handler->TrackMremap(Thread, OldAddress, RoundedOldLength, RoundedNewLength, Flags, TargetAddress);
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    const int PublishResult = AddressSpace->PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm mremap lost its prepared address-space owner after VMA tracking committed");
    }
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, OldAddress, RoundedOldLength, PendingResourceDeletion);
  if (TargetAddress != OldAddress) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, TargetAddress, RoundedNewLength, false);
  }
  return TargetAddress;
}
} // namespace FEX::HLE
