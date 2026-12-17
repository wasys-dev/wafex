// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestAdvice.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/SharedFileCodeInvalidation.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif
#include <fcntl.h>
#include <linux/falloc.h>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
  // The guest ABI includes these Linux advice values even when the host
  // libc's older mman.h does not declare them.
  constexpr int LinuxMadvFree = 8;
  constexpr int LinuxMadvRemove = 9;
  constexpr int LinuxMadvDontFork = 10;
  constexpr int LinuxMadvDoFork = 11;
  constexpr int LinuxMadvWipeOnFork = 18;
  constexpr int LinuxMadvKeepOnFork = 19;
  constexpr int LinuxMadvPopulateRead = 22;
  constexpr int LinuxMadvPopulateWrite = 23;
  constexpr int LinuxMadvDontneedLocked = 24;

  std::uint64_t ErrorResult(int Error) noexcept {
    return static_cast<std::uint64_t>(-Error);
  }

  bool RoundGuestLength(std::uint64_t Length, std::uint64_t& RoundedLength) noexcept {
    if (Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      return false;
    }
    RoundedLength = (Length + GuestPageMask) & ~GuestPageMask;
    return true;
  }

  bool IsKnownAdvice(int Advice) noexcept {
    switch (Advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_DONTNEED:
    case LinuxMadvDontneedLocked:
    case LinuxMadvRemove:
    case LinuxMadvFree:
#ifdef MADV_COLD
    case MADV_COLD:
#endif
#ifdef MADV_PAGEOUT
    case MADV_PAGEOUT:
#endif
    case LinuxMadvPopulateRead:
    case LinuxMadvPopulateWrite:
    case LinuxMadvDoFork:
    case LinuxMadvDontFork:
#ifdef MADV_MERGEABLE
    case MADV_MERGEABLE:
#endif
#ifdef MADV_UNMERGEABLE
    case MADV_UNMERGEABLE:
#endif
#ifdef MADV_HUGEPAGE
    case MADV_HUGEPAGE:
#endif
#ifdef MADV_NOHUGEPAGE
    case MADV_NOHUGEPAGE:
#endif
#ifdef MADV_COLLAPSE
    case MADV_COLLAPSE:
#endif
#ifdef MADV_DONTDUMP
    case MADV_DONTDUMP:
#endif
#ifdef MADV_DODUMP
    case MADV_DODUMP:
#endif
    case LinuxMadvWipeOnFork:
    case LinuxMadvKeepOnFork:
#ifdef MADV_GUARD_INSTALL
    case MADV_GUARD_INSTALL:
#endif
#ifdef MADV_GUARD_REMOVE
    case MADV_GUARD_REMOVE:
#endif
#ifdef MADV_SOFT_OFFLINE
    case MADV_SOFT_OFFLINE:
#endif
#ifdef MADV_HWPOISON
    case MADV_HWPOISON:
#endif
      return true;
    default: return false;
    }
  }

  bool IsStatelessHint(int Advice) noexcept {
    return Advice == MADV_NORMAL || Advice == MADV_RANDOM || Advice == MADV_SEQUENTIAL || Advice == MADV_WILLNEED;
  }

  bool IsPopulateAdvice(int Advice) noexcept {
    return Advice == LinuxMadvPopulateRead || Advice == LinuxMadvPopulateWrite;
  }

  std::uint32_t PopulateRequiredProtection(int Advice) noexcept {
    if (Advice == LinuxMadvPopulateRead) {
      return FEXCore::CPU::WasmGuestAddressSpace::Read;
    }
    return FEXCore::CPU::WasmGuestAddressSpace::Write;
  }

  bool IsAnonymousVMA(const VMATracking::VMAEntry& VMA) noexcept {
    if (!VMA.Resource) {
      return true;
    }
    return VMA.Resource->Iterator->first.dev == VMATracking::SpecialDev::Anon;
  }

  struct WillneedRequest {
    int FD;
    off_t Offset;
    off_t Length;
  };

  int QueueWillneedRequests(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Begin,
                            std::uint64_t End, std::vector<WillneedRequest>& Requests) {
    std::uint64_t Cursor = Begin;
    for (const auto& Mapping : Mappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return -EFAULT;
      }
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        return -EFAULT;
      }

      const std::uint64_t SegmentEnd = std::min(End, MappingEnd);
      const std::uint64_t SegmentLength = SegmentEnd - Cursor;
      if (!Mapping.FileSource) {
        return -EOPNOTSUPP;
      }
      const int FD = Mapping.FileSource->GetFileDescriptor();
      if (FD < 0) {
        return -EBADF;
      }

      const std::uint64_t MappingOffset = Cursor - Mapping.Base;
      if (Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
        return -EOVERFLOW;
      }
      const std::uint64_t FileOffset = Mapping.FileOffset + MappingOffset;
      const std::uint64_t MaxOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
      if (FileOffset > MaxOffset || SegmentLength > MaxOffset || SegmentLength > std::numeric_limits<std::size_t>::max()) {
        return -EOVERFLOW;
      }

      try {
        Requests.push_back({FD, static_cast<off_t>(FileOffset), static_cast<off_t>(SegmentLength)});
      } catch (const std::bad_alloc&) {
        return -ENOMEM;
      } catch (const std::length_error&) {
        return -ENOMEM;
      }

      Cursor = SegmentEnd;
      if (Cursor == End) {
        return 0;
      }
    }
    return -EFAULT;
  }

  void IssueWillneedRequests(const std::vector<WillneedRequest>& Requests) noexcept {
    for (const auto& Request : Requests) {
      // Linux madvise_willneed ignores vfs_fadvise's return value. fadvise64
      // reaches that same VFS hook while retaining the stable file reference.
      static_cast<void>(
        Wafex::HostSyscall(SYS_fadvise64, static_cast<long>(Request.FD), Request.Offset, Request.Length, POSIX_FADV_WILLNEED));
    }
  }

  int ValidatePopulateRange(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace, std::uint64_t Begin, std::uint64_t End,
                            std::uint32_t RequiredProtection, const VMATracking::VMAEntry& VMA) noexcept {
    const std::uint64_t Length = End - Begin;
    const bool HasVMAProtection = RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Read ? VMA.Prot.Readable : VMA.Prot.Writable;
    if (!HasVMAProtection) {
      // The pinned MADV_POPULATE path translates any check_vma_flags failure
      // to EINVAL before attempting a page fault.
      return -EINVAL;
    }

    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    if (!AddressSpace->PermissionsEnabledLocked(Guard)) {
      // Before the software map is enabled, guest mappings are identity
      // offsets into Wasm linear memory. Check their real host span instead
      // of treating the absent snapshot as a hole.
      if (Begin > std::numeric_limits<std::uintptr_t>::max() || Length > std::numeric_limits<std::size_t>::max() ||
          WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Begin)), static_cast<std::size_t>(Length)) != 0) {
        return -EFAULT;
      }
      return 0;
    }

    // Validate one guest page at a time so a later failure preserves COW
    // state already established by successful write-populate pages.
    std::uint64_t PageBegin = Begin;
    while (PageBegin < End) {
      const std::uint64_t PageLength = std::min(GuestPageSize, End - PageBegin);
      const auto Check = AddressSpace->CheckLocked(PageBegin, PageLength, RequiredProtection, Guard);
      switch (Check.Kind) {
      case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None: break;
      case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped: return -ENOMEM;
      case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Protection: return -EINVAL;
      case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::BusError: return -EFAULT;
      }

      // Software mappings already have their backing. Confirm every translated
      // host span is a valid linear-memory range before marking this page.
      std::uint64_t Cursor = PageBegin;
      const std::uint64_t PageEnd = PageBegin + PageLength;
      while (Cursor < PageEnd) {
        const std::uint64_t Remaining = PageEnd - Cursor;
        const auto Translation = AddressSpace->TranslateLocked(Cursor, Remaining, RequiredProtection, Guard);
        switch (Translation.Kind) {
        case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None: break;
        case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped: return -ENOMEM;
        case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Protection: return -EINVAL;
        case FEXCore::CPU::WasmGuestAddressSpace::CheckKind::BusError: return -EFAULT;
        }
        if (Translation.Length == 0 || Translation.Length > Remaining || Translation.HostAddress > std::numeric_limits<std::uintptr_t>::max() ||
            Translation.Length > std::numeric_limits<std::size_t>::max() ||
            WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Translation.HostAddress)),
                                     static_cast<std::size_t>(Translation.Length)) != 0) {
          return -EFAULT;
        }
        Cursor += Translation.Length;
      }
      if (RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Write) {
        AddressSpace->MarkPrivateFileCowLocked(PageBegin, PageLength, Guard);
      }
      PageBegin = PageEnd;
    }
    return 0;
  }

  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> AllocateGuestAlignedBacking(std::uint64_t Length, std::uint64_t& HostBase) noexcept {
    if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      errno = ENOMEM;
      return {};
    }

    errno = 0;
    auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(Length + GuestPageMask);
    if (!Backing) {
      return {};
    }

    const std::uint64_t UnalignedBase = Backing->HostBase();
    const std::uint64_t Offset = (GuestPageSize - (UnalignedBase & GuestPageMask)) & GuestPageMask;
    if (UnalignedBase > std::numeric_limits<std::uint64_t>::max() - Offset || Offset > Backing->Length() || Length > Backing->Length() - Offset) {
      errno = ENOMEM;
      return {};
    }

    HostBase = UnalignedBase + Offset;
    return Backing;
  }

  int BuildResetOverlays(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& CurrentMappings, std::uint64_t Begin,
                         std::uint64_t End, bool FileBackedVMA, std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Overlays) {
    std::uint64_t Cursor = Begin;
    std::size_t SegmentCount = 0;
    std::uint64_t CommittedAnonymousBytes = 0;
    for (const auto& Mapping : CurrentMappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return -EFAULT;
      }
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        return -EFAULT;
      }
      if (Mapping.Shared || FileBackedVMA != static_cast<bool>(Mapping.FileSource) || (Mapping.BusError && !Mapping.FileSource)) {
        return -EOPNOTSUPP;
      }
      const std::uint64_t SliceEnd = std::min(End, MappingEnd);
      if (!Mapping.FileSource && Mapping.Protection != 0) {
        CommittedAnonymousBytes += SliceEnd - Cursor;
      }
      Cursor = SliceEnd;
      ++SegmentCount;
      if (Cursor == End) {
        break;
      }
    }
    if (Cursor != End) {
      return -EFAULT;
    }

    try {
      if (SegmentCount > std::numeric_limits<std::size_t>::max() / 2) {
        return -ENOMEM;
      }
      Overlays.reserve(SegmentCount * 2);
    } catch (const std::bad_alloc&) {
      return -ENOMEM;
    } catch (const std::length_error&) {
      return -ENOMEM;
    }

    std::uint64_t AnonymousHostBase {};
    std::shared_ptr<FEXCore::CPU::WasmGuestBacking> AnonymousBacking;
    if (CommittedAnonymousBytes != 0) {
      AnonymousBacking = AllocateGuestAlignedBacking(CommittedAnonymousBytes, AnonymousHostBase);
      if (!AnonymousBacking) {
        return -(errno != 0 ? errno : ENOMEM);
      }
    }
    std::uint64_t CommittedAnonymousOffset = 0;

    Cursor = Begin;
    for (const auto& Mapping : CurrentMappings) {
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      const std::uint64_t SliceBegin = Cursor;
      const std::uint64_t SliceEnd = std::min(End, MappingEnd);
      const std::uint64_t SliceLength = SliceEnd - SliceBegin;
      if (Mapping.FileSource) {
        const std::uint64_t MappingOffset = SliceBegin - Mapping.Base;
        if (Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
          return -EOVERFLOW;
        }
        const std::uint64_t FileOffset = Mapping.FileOffset + MappingOffset;
        errno = 0;
        auto FileBacking = FEXCore::CPU::WasmGuestBacking::MapFile(Mapping.FileSource, FileOffset, SliceLength, false, false);
        if (!FileBacking) {
          return -(errno != 0 ? errno : ENOMEM);
        }

        const auto& Backing = FileBacking->Backing;
        if (!Backing || FileBacking->DataOffset > Backing->Length() || SliceLength > Backing->Length() - FileBacking->DataOffset ||
            FileBacking->FileAccessibleLength > SliceLength || (FileBacking->FileAccessibleLength & GuestPageMask) != 0 ||
            Backing->HostBase() > std::numeric_limits<std::uint64_t>::max() - FileBacking->DataOffset) {
          return -EOVERFLOW;
        }
        const std::uint64_t HostBase = Backing->HostBase() + FileBacking->DataOffset;
        const std::shared_ptr<void> BackingOwner {Backing};
        const auto& PrivateFileState = FileBacking->PrivateFileState;
        const std::uint64_t FileAccessibleLength = FileBacking->FileAccessibleLength;

        if (FileAccessibleLength != 0) {
          Overlays.push_back({.Base = SliceBegin, .Length = FileAccessibleLength, .Protection = Mapping.Protection,
                              .BackingBase = HostBase, .BackingOwner = BackingOwner, .MaximumProtection = Mapping.MaximumProtection,
                              .FileSource = Mapping.FileSource, .FileOffset = FileOffset, .PrivateFileState = PrivateFileState,
                              .DontFork = Mapping.DontFork});
        }
        const std::uint64_t BusErrorLength = SliceLength - FileAccessibleLength;
        if (BusErrorLength != 0) {
          if (SliceBegin > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength ||
              HostBase > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength ||
              FileOffset > std::numeric_limits<std::uint64_t>::max() - FileAccessibleLength) {
            return -EOVERFLOW;
          }
          Overlays.push_back({.Base = SliceBegin + FileAccessibleLength, .Length = BusErrorLength, .Protection = Mapping.Protection,
                              .BackingBase = HostBase + FileAccessibleLength, .BackingOwner = BackingOwner, .BusError = true,
                              .MaximumProtection = Mapping.MaximumProtection, .FileSource = Mapping.FileSource,
                              .FileOffset = FileOffset + FileAccessibleLength, .PrivateFileState = PrivateFileState,
                              .PrivateFileImageOffset = FileAccessibleLength, .DontFork = Mapping.DontFork});
        }
      } else if (Mapping.Protection == 0) {
        Overlays.push_back({.Base = SliceBegin,
                            .Length = SliceLength,
                            .Protection = 0,
                            .BackingBase = std::nullopt,
                            .BackingOwner = {},
                            .MaximumProtection = Mapping.MaximumProtection,
                            .GrowDown = Mapping.GrowDown,
                            .WipeOnFork = Mapping.WipeOnFork,
                            .DontFork = Mapping.DontFork,
                            .LazyUnbacked = true});
      } else {
        if (AnonymousHostBase > std::numeric_limits<std::uint64_t>::max() - CommittedAnonymousOffset) {
          return -ENOMEM;
        }
        Overlays.push_back({.Base = SliceBegin,
                            .Length = SliceLength,
                            .Protection = Mapping.Protection,
                            .BackingBase = AnonymousHostBase + CommittedAnonymousOffset,
                            .BackingOwner = AnonymousBacking,
                            .MaximumProtection = Mapping.MaximumProtection,
                            .GrowDown = Mapping.GrowDown,
                            .WipeOnFork = Mapping.WipeOnFork,
                            .DontFork = Mapping.DontFork});
        CommittedAnonymousOffset += SliceLength;
      }
      Cursor = SliceEnd;
      if (Cursor == End) {
        break;
      }
    }
    return 0;
  }

  bool ZeroPageIfNonZero(std::uint8_t* PagePtr) noexcept {
#if defined(__wasm_simd128__)
    const auto* VecPtr = reinterpret_cast<const v128_t*>(PagePtr);
    v128_t Acc = wasm_i64x2_splat(0);
    for (std::size_t i = 0; i < GuestPageSize / sizeof(v128_t); i += 4) {
      const v128_t V0 = wasm_v128_load(&VecPtr[i + 0]);
      const v128_t V1 = wasm_v128_load(&VecPtr[i + 1]);
      const v128_t V2 = wasm_v128_load(&VecPtr[i + 2]);
      const v128_t V3 = wasm_v128_load(&VecPtr[i + 3]);
      Acc = wasm_v128_or(Acc, wasm_v128_or(wasm_v128_or(V0, V1), wasm_v128_or(V2, V3)));
    }
    if (!wasm_v128_any_true(Acc)) {
      return false;
    }
#else
    std::uint64_t Acc = 0;
    for (std::size_t Off = 0; Off < GuestPageSize; Off += sizeof(std::uint64_t)) {
      std::uint64_t Word = 0;
      std::memcpy(&Word, PagePtr + Off, sizeof(Word));
      Acc |= Word;
    }
    if (Acc == 0) {
      return false;
    }
#endif
    std::memset(PagePtr, 0, GuestPageSize);
    return true;
  }

  bool TryResetPrivateAnonymousInPlace(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& CurrentMappings,
                                       FEXCore::CPU::WasmGuestAddressSpace& AddressSpace,
                                       std::uint64_t Begin, std::uint64_t End) noexcept {
    if (Begin >= End || ((Begin | End) & GuestPageMask) != 0) {
      return false;
    }

    std::uint64_t Cursor = Begin;
    for (const auto& Mapping : CurrentMappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return false;
      }
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        return false;
      }
      if (Mapping.Shared || Mapping.FileSource || Mapping.BusError || Mapping.AuxiliaryReadBacking ||
          (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0) {
        return false;
      }
      const std::uint64_t SliceBegin = Cursor;
      const std::uint64_t SliceEnd = std::min(End, MappingEnd);
      if (!Mapping.LazyUnbacked) {
        if (Mapping.Protection == 0 || !Mapping.BackingBase.has_value()) {
          return false;
        }
        const std::uint64_t Offset = SliceBegin - Mapping.Base;
        const std::uint64_t SliceLen = SliceEnd - SliceBegin;
        if (*Mapping.BackingBase > std::numeric_limits<std::uint64_t>::max() - Offset ||
            *Mapping.BackingBase + Offset > std::numeric_limits<std::uint64_t>::max() - SliceLen) {
          return false;
        }
        const std::uint64_t SliceHostBegin = *Mapping.BackingBase + Offset;
        const std::uint64_t SliceHostEnd = SliceHostBegin + SliceLen;
        for (const auto& Other : CurrentMappings) {
          if (Other.Base == Mapping.Base && Other.Length == Mapping.Length) {
            continue;
          }
          if (Other.LazyUnbacked || !Other.BackingBase.has_value() || Other.Length == 0) {
            continue;
          }
          if (*Other.BackingBase > std::numeric_limits<std::uint64_t>::max() - Other.Length) {
            return false;
          }
          const std::uint64_t OtherHostBegin = *Other.BackingBase;
          const std::uint64_t OtherHostEnd = OtherHostBegin + Other.Length;
          if (SliceHostBegin < OtherHostEnd && OtherHostBegin < SliceHostEnd) {
            return false;
          }
        }
      }
      Cursor = SliceEnd;
      if (Cursor == End) {
        break;
      }
    }
    if (Cursor != End) {
      return false;
    }

    const std::uint64_t Identity = AddressSpace.GetIdentity();
    const bool TrackDirty = FEXCore::CPU::ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) != 0;

    Cursor = Begin;
    for (const auto& Mapping : CurrentMappings) {
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      const std::uint64_t SliceBegin = Cursor;
      const std::uint64_t SliceEnd = std::min(End, MappingEnd);
      const std::uint64_t SliceLen = SliceEnd - SliceBegin;
      if (!Mapping.LazyUnbacked) {
        const std::uint64_t HostBase = *Mapping.BackingBase + (SliceBegin - Mapping.Base);
        for (std::uint64_t Off = 0; Off < SliceLen; Off += GuestPageSize) {
          auto* PagePtr = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(HostBase + Off));
          if (ZeroPageIfNonZero(PagePtr) && TrackDirty) {
            FEXCore::CPU::MarkGuestDirtyRange(SliceBegin + Off, GuestPageSize, Identity);
          }
        }
      }
      Cursor = SliceEnd;
      if (Cursor == End) {
        break;
      }
    }
    return true;
  }

  int ValidateSharedDontneedMappings(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& CurrentMappings,
                                    std::uint64_t Begin, std::uint64_t End, bool FileBackedVMA) noexcept {
    std::uint64_t Cursor = Begin;
    const FEXCore::CPU::WasmGuestFileSource* FileSource {};
    std::uint64_t ExpectedFileOffset {};
    for (const auto& Mapping : CurrentMappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return -EFAULT;
      }
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        return -EFAULT;
      }
      if (!Mapping.Shared || FileBackedVMA != static_cast<bool>(Mapping.FileSource) || (Mapping.BusError && !Mapping.FileSource)) {
        return -EOPNOTSUPP;
      }
      if (Mapping.FileSource) {
        if (!Mapping.FileSource->IsRegularFile() || (FileSource && FileSource != Mapping.FileSource.get())) {
          return -EOPNOTSUPP;
        }
        const std::uint64_t MappingOffset = Cursor - Mapping.Base;
        if (Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
          return -EOVERFLOW;
        }
        const std::uint64_t FileOffset = Mapping.FileOffset + MappingOffset;
        if (FileSource && FileOffset != ExpectedFileOffset) {
          return -EFAULT;
        }
        FileSource = Mapping.FileSource.get();
        const std::uint64_t SegmentEnd = std::min(End, MappingEnd);
        const std::uint64_t SegmentLength = SegmentEnd - Cursor;
        if (FileOffset > std::numeric_limits<std::uint64_t>::max() - SegmentLength) {
          return -EOVERFLOW;
        }
        ExpectedFileOffset = FileOffset + SegmentLength;
      }

      Cursor = std::min(End, MappingEnd);
      if (Cursor == End) {
        return 0;
      }
    }
    return -EFAULT;
  }

  struct MadvRemoveRequest {
    std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> FileSource;
    std::uint64_t FileOffset {};
    std::uint64_t Length {};
    std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> FileChunks;
  };

  int PrepareMadvRemoveRequest(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& CurrentMappings,
                              FEXCore::CPU::WasmGuestAddressSpace* AddressSpace, const VMATracking::VMAEntry& VMA,
                              std::uint64_t Begin, std::uint64_t End, MadvRemoveRequest& Request) noexcept {
    if (Begin >= End) {
      return -EINVAL;
    }

    std::uint64_t Cursor = Begin;
    std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> FileSource;
    std::uint64_t FileOffset {};
    for (const auto& Mapping : CurrentMappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return -EFAULT;
      }
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        return -EFAULT;
      }

      if (!Mapping.FileSource) {
        // madvise_remove needs an underlying file even before it checks
        // whether the mapping may be written.
        return -EINVAL;
      }
      if (!VMA.Flags.Shared || !Mapping.Shared || (Mapping.MaximumProtection & FEXCore::CPU::WasmGuestAddressSpace::Write) == 0 ||
          !Mapping.FileSource->IsWritable()) {
        return -EACCES;
      }

      const std::uint64_t MappingOffset = Cursor - Mapping.Base;
      if (Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
        return -EOVERFLOW;
      }
      const std::uint64_t CurrentFileOffset = Mapping.FileOffset + MappingOffset;
      if (!FileSource) {
        FileSource = Mapping.FileSource;
        FileOffset = CurrentFileOffset;
      } else {
        if (FileSource->GetDevice() != Mapping.FileSource->GetDevice() || FileSource->GetInode() != Mapping.FileSource->GetInode() ||
            Cursor - Begin > std::numeric_limits<std::uint64_t>::max() - FileOffset ||
            CurrentFileOffset != FileOffset + (Cursor - Begin)) {
          return -EIO;
        }
      }

      Cursor = std::min(End, MappingEnd);
      if (Cursor == End) {
        break;
      }
    }
    if (Cursor != End || !FileSource) {
      return -EFAULT;
    }

    const std::uint64_t Length = End - Begin;
    const std::uint64_t MaxHostOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (FileSource->GetFileDescriptor() < 0) {
      return -EBADF;
    }
    if (FileOffset > MaxHostOffset || Length > MaxHostOffset || FileOffset > std::numeric_limits<std::uint64_t>::max() - Length) {
      return -EOVERFLOW;
    }

    const int CollectResult = AddressSpace->GetSharedFileBacking().CollectFileChunks(FileSource->GetDevice(), FileSource->GetInode(),
                                                                                     Request.FileChunks);
    if (CollectResult != 0) {
      return CollectResult;
    }
    Request.FileSource = std::move(FileSource);
    Request.FileOffset = FileOffset;
    Request.Length = Length;
    return 0;
  }

  int CallMadvRemove(const MadvRemoveRequest& Request) noexcept {
    constexpr int Mode = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_fallocate, static_cast<long>(Request.FileSource->GetFileDescriptor()),
                                            static_cast<long>(Mode), static_cast<off_t>(Request.FileOffset),
                                            static_cast<off_t>(Request.Length));
    if (Result == -1) {
      return -(errno != 0 ? errno : EIO);
    }
    return 0;
  }

  void ClearRemovedSharedFileRange(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace, const MadvRemoveRequest& Request) noexcept {
    constexpr std::size_t ZeroChunkSize = 4096;
    const std::array<std::byte, ZeroChunkSize> ZeroChunk {};
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    std::uint64_t FileOffset = Request.FileOffset;
    std::uint64_t Remaining = Request.Length;
    while (Remaining != 0) {
      const std::size_t ChunkLength = static_cast<std::size_t>(std::min<std::uint64_t>(Remaining, ZeroChunk.size()));
      AddressSpace->GetSharedFileBacking().UpdateInitializedBytes(Request.FileChunks, FileOffset,
                                                                 std::span<const std::byte> {ZeroChunk.data(), ChunkLength});
      FileOffset += ChunkLength;
      Remaining -= ChunkLength;
    }
  }

} // namespace

std::uint64_t WasmAdviseGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                    std::uint64_t Address, std::uint64_t Length, int Advice) {
  if (!IsKnownAdvice(Advice)) {
    return ErrorResult(EINVAL);
  }
  if ((Address & GuestPageMask) != 0) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t RoundedLength {};
  if (!RoundGuestLength(Length, RoundedLength) || RoundedLength > std::numeric_limits<std::uint64_t>::max() - Address) {
    return ErrorResult(EINVAL);
  }
  if (RoundedLength == 0) {
    return 0;
  }
  // Linux only distinguishes these advice values for VM_LOCKED eligibility.
  // The current software mappings cannot acquire VM_LOCKED.
  const bool DontneedAdvice = Advice == MADV_DONTNEED || Advice == LinuxMadvDontneedLocked;
  const bool PopulateAdvice = IsPopulateAdvice(Advice);
  const bool ForkWipeAdvice = Advice == LinuxMadvWipeOnFork || Advice == LinuxMadvKeepOnFork;
  const bool ForkInheritanceAdvice = Advice == LinuxMadvDontFork || Advice == LinuxMadvDoFork;
  const bool ForkAdvice = ForkWipeAdvice || ForkInheritanceAdvice;
  const bool NeedsAddressSpace = DontneedAdvice || Advice == LinuxMadvFree || Advice == LinuxMadvRemove || PopulateAdvice || ForkAdvice;
  if (!NeedsAddressSpace && !IsStatelessHint(Advice)) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (Handler == nullptr || Thread == nullptr || (NeedsAddressSpace && Context == nullptr)) {
    return ErrorResult(EINVAL);
  }

  const std::uint64_t End = Address + RoundedLength;
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace {};
  if (NeedsAddressSpace || (Advice == MADV_WILLNEED && Context != nullptr)) {
    auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
    try {
      AddressSpace = &ContextImpl->GetWasmAddressSpace();
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    }
  }

  bool AnyChanged {};
  bool HasHole {};
  std::uint64_t Result {};
  bool MappingsCaptured {};
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<WillneedRequest> WillneedRequests;
  std::vector<SharedFileCodeInvalidationRange> CodeInvalidations;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    if (DontneedAdvice || Advice == LinuxMadvFree || Advice == LinuxMadvRemove) {
      const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
      if (CaptureResult != 0) {
        return static_cast<std::uint64_t>(CaptureResult);
      }
      MappingsCaptured = true;
    }

    auto& VMAs = Handler->VMATracking.VMAs;
    auto VMAIt = VMAs.upper_bound(Address);
    if (VMAIt != VMAs.begin()) {
      auto Previous = std::prev(VMAIt);
      if (Previous->second.Length > std::numeric_limits<std::uint64_t>::max() - Previous->first) {
        return ErrorResult(EFAULT);
      }
      if (Previous->first + Previous->second.Length > Address) {
        VMAIt = Previous;
      }
    }

    std::uint64_t Cursor = Address;
    while (Cursor < End) {
      if (VMAIt == VMAs.end()) {
        if (PopulateAdvice) {
          Result = ErrorResult(ENOMEM);
        } else {
          HasHole = true;
        }
        break;
      }

      const std::uint64_t VMAAddress = VMAIt->first;
      const auto& VMA = VMAIt->second;
      if (VMA.Length > std::numeric_limits<std::uint64_t>::max() - VMAAddress) {
        Result = ErrorResult(EFAULT);
        break;
      }
      const std::uint64_t VMAEnd = VMAAddress + VMA.Length;
      if (VMAEnd <= Cursor) {
        ++VMAIt;
        continue;
      }
      if (VMAAddress > Cursor) {
        if (PopulateAdvice) {
          Result = ErrorResult(ENOMEM);
          break;
        }
        HasHole = true;
        Cursor = VMAAddress;
        if (Cursor >= End) {
          break;
        }
      }

      const std::uint64_t RegionBegin = std::max(Cursor, VMAAddress);
      const std::uint64_t RegionEnd = std::min(End, VMAEnd);
      if (ForkAdvice) {
        const bool Wipe = Advice == LinuxMadvWipeOnFork;
        if (Wipe && (VMA.Flags.Shared || !IsAnonymousVMA(VMA))) {
          Result = ErrorResult(EINVAL);
          break;
        }
        const int PolicyResult = ForkWipeAdvice
          ? AddressSpace->SetWipeOnFork(RegionBegin, RegionEnd - RegionBegin, Wipe)
          : AddressSpace->SetDontFork(RegionBegin, RegionEnd - RegionBegin, Advice == LinuxMadvDontFork);
        if (PolicyResult != 0) {
          Result = static_cast<std::uint64_t>(PolicyResult);
          break;
        }
      }
      if (PopulateAdvice) {
        const int PopulateResult = ValidatePopulateRange(AddressSpace, RegionBegin, RegionEnd, PopulateRequiredProtection(Advice), VMA);
        if (PopulateResult != 0) {
          Result = ErrorResult(-PopulateResult);
          break;
        }
      }
      if (Advice == MADV_WILLNEED && !IsAnonymousVMA(VMA)) {
        if (AddressSpace == nullptr) {
          Result = ErrorResult(EOPNOTSUPP);
          break;
        }
        if (!MappingsCaptured) {
          const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
          if (CaptureResult != 0) {
            Result = static_cast<std::uint64_t>(CaptureResult);
            break;
          }
          MappingsCaptured = true;
          try {
            WillneedRequests.reserve(CurrentMappings.size());
          } catch (const std::bad_alloc&) {
            Result = ErrorResult(ENOMEM);
            break;
          } catch (const std::length_error&) {
            Result = ErrorResult(ENOMEM);
            break;
          }
        }

        const int QueueResult = QueueWillneedRequests(CurrentMappings, RegionBegin, RegionEnd, WillneedRequests);
        if (QueueResult != 0) {
          Result = static_cast<std::uint64_t>(QueueResult);
          break;
        }
      }
      if (Advice == LinuxMadvRemove) {
        MadvRemoveRequest Request;
        const int PrepareResult = PrepareMadvRemoveRequest(CurrentMappings, AddressSpace, VMA, RegionBegin, RegionEnd, Request);
        if (PrepareResult != 0) {
          Result = static_cast<std::uint64_t>(PrepareResult);
          break;
        }

        std::vector<SharedFileCodeInvalidationRange> RequestCodeInvalidations;
        const int InvalidationResult = CollectSharedFileCodeInvalidationRanges(
          CurrentMappings, Request.FileSource->GetDevice(), Request.FileSource->GetInode(), Request.FileOffset, Request.Length,
          RequestCodeInvalidations);
        if (InvalidationResult != 0) {
          Result = ErrorResult(-InvalidationResult);
          break;
        }
        if (RequestCodeInvalidations.size() > CodeInvalidations.max_size() - CodeInvalidations.size()) {
          Result = ErrorResult(ENOMEM);
          break;
        }
        try {
          CodeInvalidations.reserve(CodeInvalidations.size() + RequestCodeInvalidations.size());
        } catch (const std::bad_alloc&) {
          Result = ErrorResult(ENOMEM);
          break;
        } catch (const std::length_error&) {
          Result = ErrorResult(ENOMEM);
          break;
        }

        // Keep the VMA transaction serialized while the host punches the
        // shared file, but do not hold the guest-memory spin guard across the
        // host syscall. The cache commit below uses only a short guard.
        const int RemoveResult = CallMadvRemove(Request);
        if (RemoveResult != 0) {
          Result = static_cast<std::uint64_t>(RemoveResult);
          break;
        }
        ClearRemovedSharedFileRange(AddressSpace, Request);
        CodeInvalidations.insert(CodeInvalidations.end(), RequestCodeInvalidations.begin(), RequestCodeInvalidations.end());
        AnyChanged = true;
      }
      if (DontneedAdvice || Advice == LinuxMadvFree) {
        const bool FileBackedVMA = VMA.Resource != nullptr && !IsAnonymousVMA(VMA);
        if (Advice == LinuxMadvFree) {
          // MADV_FREE is valid only for private anonymous VMAs. The current
          // NOMMU profile cannot create VM_LOCKED, hugetlb, or PFNMAP VMAs.
          if (VMA.Flags.Shared || !IsAnonymousVMA(VMA)) {
            Result = ErrorResult(EINVAL);
            break;
          }
        } else if (VMA.Flags.Shared) {
          // The software mapping already owns the shared file/shmem backing.
          // Keeping it resident is equivalent to a DONTNEED drop followed by
          // immediate refault, without clearing dirty data visible to aliases.
          const int ValidateResult = ValidateSharedDontneedMappings(CurrentMappings, RegionBegin, RegionEnd, FileBackedVMA);
          if (ValidateResult != 0) {
            Result = static_cast<std::uint64_t>(ValidateResult);
            break;
          }
        } else if (VMA.Resource != nullptr && !FileBackedVMA) {
          Result = ErrorResult(EOPNOTSUPP);
          break;
        }

        if (DontneedAdvice && VMA.Flags.Shared) {
          // No overlay: preserve the shared backing and any EOF BusError
          // mappings, as a fault after Linux's PTE zap restores the same data.
        } else if (!(DontneedAdvice && FileBackedVMA) &&
                   TryResetPrivateAnonymousInPlace(CurrentMappings, *AddressSpace, RegionBegin, RegionEnd)) {
          // Non-executable private anonymous range reset in place without
          // churning host backing or bumping the guest memory epoch.
        } else {
          std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
          const int OverlayResult = BuildResetOverlays(CurrentMappings, RegionBegin, RegionEnd,
                                                       DontneedAdvice && FileBackedVMA, Overlays);
          if (OverlayResult != 0) {
            Result = static_cast<std::uint64_t>(OverlayResult);
            break;
          }

          FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
          const int PrepareResult = AddressSpace->PrepareCurrentOverlays(Overlays, false, Prepared);
          if (PrepareResult != 0) {
            Result = static_cast<std::uint64_t>(PrepareResult);
            break;
          }
          const int PublishResult = AddressSpace->PublishMappings(std::move(Prepared));
          if (PublishResult != 0) {
            ERROR_AND_DIE_FMT("Wasm madvise lost its prepared address-space owner");
          }
          // MADV_FREE is lazy on Linux, but a page reclaimed immediately is
          // allowed to read as zero. This software mapping backend chooses that
          // permitted outcome by replacing the private anonymous backing now.
          AnyChanged = true;
        }
      }

      Cursor = RegionEnd;
      if (Cursor >= End) {
        break;
      }
      ++VMAIt;
    }
  }

  IssueWillneedRequests(WillneedRequests);

  if (AnyChanged) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, Address, RoundedLength, false);
  }
  InvalidateSharedFileCodeRanges(Handler, Thread, CodeInvalidations, std::numeric_limits<std::uint64_t>::max());
  if (Result != 0) {
    return Result;
  }
  return HasHole ? ErrorResult(ENOMEM) : 0;
}
} // namespace FEX::HLE
