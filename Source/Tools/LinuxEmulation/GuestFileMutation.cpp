// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileMutation.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/SharedFileCodeInvalidation.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Tools/LinuxEmulation/SharedFileLeaseClient.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/limits.h>
#include <linux/magic.h>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/types.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;

  uint64_t ErrorResult(int Error) noexcept {
    return static_cast<uint64_t>(-Error);
  }

  uint64_t HostErrorResult() noexcept {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  class ScopedFileDescriptor final {
  public:
    explicit ScopedFileDescriptor(int FD, bool OwnsFD = true) noexcept
      : FD {FD}
      , OwnsFD {OwnsFD} {}

    ~ScopedFileDescriptor() noexcept {
      const int SavedErrno = errno;
      if (FD >= 0 && OwnsFD) {
        (void)::close(FD);
      }
      errno = SavedErrno;
    }

    ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
    ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;

    [[nodiscard]] int Get() const noexcept {
      return FD;
    }

  private:
    int FD;
    bool OwnsFD {true};
  };

  uint64_t CallHostFtruncate(int FD, int64_t Length) noexcept {
    static_assert(sizeof(off_t) == sizeof(Length));
    errno = 0;
    if (::ftruncate(FD, static_cast<off_t>(Length)) != 0) {
      return HostErrorResult();
    }
    return 0;
  }

  uint64_t CallHostTruncateViaPathFD(int FD, int64_t Length) noexcept {
    static_assert(sizeof(off_t) == sizeof(Length));
    char StablePath[64];
    const int PathLength = std::snprintf(StablePath, sizeof(StablePath), "/proc/self/fd/%d", FD);
    if (PathLength < 0 || static_cast<std::size_t>(PathLength) >= sizeof(StablePath)) {
      return ErrorResult(EOVERFLOW);
    }
    errno = 0;
    if (::truncate(StablePath, static_cast<off_t>(Length)) != 0) {
      return HostErrorResult();
    }
    return 0;
  }

  int ErrorFromNegativeResult(int Result) noexcept {
    if (Result >= 0 || Result == std::numeric_limits<int>::min()) {
      return EIO;
    }
    return -Result;
  }

  bool IsSoftwareAddressSpaceEnabled(FEXCore::Core::CpuStateFrame* Frame) noexcept {
    if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
      return false;
    }
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    return Frame->WasmAddressSpace->PermissionsEnabledLocked(Guard);
  }

  struct GuestInvalidationRange {
    std::uint64_t Base;
    std::uint64_t Length;
  };

  struct PartialPageTail {
    std::uint64_t GuestAddress;
    std::uint64_t HostAddress;
    std::uint64_t Length;
    std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState> PrivateFileState;
    std::uint64_t PrivateFileImageOffset;
  };

  struct FileTransferRange {
    std::uint64_t Begin;
    std::uint64_t End;
  };

  struct CowPageRange {
    std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState> PrivateFileState;
    std::uint64_t ImageOffset;
    std::uint64_t Length;
    std::uint64_t FileOffset;
  };

  class PreparedGrowthCacheRollback final {
  public:
    PreparedGrowthCacheRollback() noexcept = default;

    void Arm(FEXCore::CPU::WasmGuestSharedFileBacking& Backing, std::uint64_t Device, std::uint64_t Inode,
             std::uint64_t Begin, std::uint64_t End) noexcept {
      this->Backing = &Backing;
      this->Device = Device;
      this->Inode = Inode;
      this->Begin = Begin;
      this->End = End;
      Active = Begin < End;
    }

    ~PreparedGrowthCacheRollback() noexcept {
      if (Active && Backing != nullptr) {
        FEXCore::CPU::WasmGuestMemoryGuard Guard;
        Backing->ResetPreparedFileGrowth(Device, Inode, Begin, End);
      }
    }

    void ResetSuffix(std::uint64_t From, const FEXCore::CPU::WasmGuestMemoryGuard&) noexcept {
      if (!Active || Backing == nullptr) {
        return;
      }
      Backing->ResetPreparedFileGrowth(Device, Inode, std::max(Begin, From), End);
      Active = false;
    }

    void Disarm() noexcept {
      Active = false;
    }

  private:
    FEXCore::CPU::WasmGuestSharedFileBacking* Backing {};
    std::uint64_t Device {};
    std::uint64_t Inode {};
    std::uint64_t Begin {};
    std::uint64_t End {};
    bool Active {};
  };

  bool RoundGuestFileSize(std::uint64_t Size, std::uint64_t& RoundedSize) noexcept {
    if (Size > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
      return false;
    }
    RoundedSize = (Size + GuestPageMask) & ~GuestPageMask;
    return true;
  }

  bool IsSameRegularFile(const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping, const struct stat& FileStatus) noexcept {
    const auto& Source = Mapping.FileSource;
    return Source && Source->IsRegularFile() && Source->GetDevice() == static_cast<std::uint64_t>(FileStatus.st_dev) &&
           Source->GetInode() == static_cast<std::uint64_t>(FileStatus.st_ino);
  }

  bool HasSameOwner(const std::shared_ptr<void>& UntypedOwner,
                    const std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>& TypedOwner) noexcept {
    if (!UntypedOwner || !TypedOwner) {
      return false;
    }
    const std::shared_ptr<void> Owner {TypedOwner};
    return !UntypedOwner.owner_before(Owner) && !Owner.owner_before(UntypedOwner);
  }

  int PrepareFileGrowthOverlay(const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Existing,
                               std::uint64_t Begin, std::uint64_t End,
                               FEXCore::CPU::WasmGuestSharedFileBacking& SharedFileBacking,
                               std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Overlays,
                               std::vector<CowPageRange>& CowRangesToClear) {
    if (!Existing.BusError || Begin >= End || Begin < Existing.FileOffset ||
        ((Begin | End) & GuestPageMask) != 0 || End - Existing.FileOffset > Existing.Length ||
        Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base) {
      return -EOPNOTSUPP;
    }
    auto Overlay = Existing;
    Overlay.Base += Begin - Existing.FileOffset;
    Overlay.FileOffset = Begin;
    Overlay.BusError = false;

    if (!Existing.Shared) {
      if (!Existing.PrivateFileState || Existing.PrivateFileImageOffset > Existing.PrivateFileState->Length() ||
          Existing.Length > Existing.PrivateFileState->Length() - Existing.PrivateFileImageOffset) {
        return -EOPNOTSUPP;
      }
      Overlay.Length = End - Begin;
      Overlay.PrivateFileImageOffset += Begin - Existing.FileOffset;
      errno = 0;
      auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(Overlay.Length);
      if (!Backing) {
        return -(errno != 0 ? errno : ENOMEM);
      }
      Overlay.BackingBase = Backing->HostBase();
      Overlay.BackingOwner = std::move(Backing);
      CowRangesToClear.push_back({Overlay.PrivateFileState, Overlay.PrivateFileImageOffset, Overlay.Length, Begin});
      Overlays.push_back(std::move(Overlay));
      return 0;
    }

    Overlay.PrivateFileState.reset();
    Overlay.PrivateFileImageOffset = 0;
    Overlay.Length = 0;
    for (auto Offset = Begin; Offset < End; Offset += GuestPageSize) {
      auto Page = SharedFileBacking.AcquirePage(Existing.FileSource, Offset, 0);
      if (!Page) {
        return -(errno != 0 ? errno : ENOMEM);
      }
      if (!Page->Owner || Page->HostAddress > std::numeric_limits<std::uintptr_t>::max() ||
          WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Page->HostAddress)),
                                   static_cast<std::size_t>(GuestPageSize)) != 0) {
        return -EFAULT;
      }
      if (Overlay.Length != 0 && HasSameOwner(Overlay.SharedFileChunk, Page->Owner) &&
          *Overlay.BackingBase + Overlay.Length == Page->HostAddress) {
        Overlay.Length += GuestPageSize;
        continue;
      }
      if (Overlay.Length != 0) {
        Overlays.push_back(Overlay);
      }
      Overlay.Base = Existing.Base + (Offset - Existing.FileOffset);
      Overlay.Length = GuestPageSize;
      Overlay.BackingBase = Page->HostAddress;
      Overlay.BackingOwner = Page->Owner;
      Overlay.FileOffset = Offset;
      Overlay.SharedFileChunk = Page->Owner;
    }
    Overlays.push_back(std::move(Overlay));
    return 0;
  }

  int PrepareFileSizeMappings(
    const struct stat& FileStatus, std::uint64_t NewSize, const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& CurrentMappings,
    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Overlays, std::vector<GuestInvalidationRange>& Invalidations,
    std::vector<PartialPageTail>& PartialPageTails, FEXCore::CPU::WasmGuestSharedFileBacking& SharedFileBacking,
    std::vector<CowPageRange>& CowRangesToClear,
    std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>>& StatesToSync,
    bool ZeroNewlyExposedBytes, bool PreserveWritableAuxiliaryOnShrink = false) {
    using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
    if (FileStatus.st_size < 0) {
      return -EOPNOTSUPP;
    }

    const std::uint64_t OldSize = static_cast<std::uint64_t>(FileStatus.st_size);
    if (OldSize == NewSize) {
      return 0;
    }

    const bool HasMatchingMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(),
                                                 [&](const Mapping& Existing) { return IsSameRegularFile(Existing, FileStatus); });
    if (!HasMatchingMappings) {
      return 0;
    }
    std::uint64_t RoundedOldSize {};
    std::uint64_t RoundedNewSize {};
    if (!RoundGuestFileSize(OldSize, RoundedOldSize) || !RoundGuestFileSize(NewSize, RoundedNewSize)) {
      return -EOVERFLOW;
    }

    for (const Mapping& Existing : CurrentMappings) {
      if (!IsSameRegularFile(Existing, FileStatus)) {
        continue;
      }
      if (Existing.Shared) {
        // FEX-managed MAP_SHARED pages are cached by file identity and may be
        // aliased at multiple guest addresses. The caller keeps all live cache
        // chunks pinned until the file-size transaction commits.
        if (Existing.Length == 0 || Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base ||
            Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.FileOffset) {
          return -EOPNOTSUPP;
        }

        const std::uint64_t FileEnd = Existing.FileOffset + Existing.Length;
        if (Existing.FileOffset < RoundedOldSize && FileEnd > RoundedOldSize) {
          return -EOPNOTSUPP;
        }
        const bool ExpectedBusError = Existing.FileOffset >= RoundedOldSize;
        const bool PreserveWritableAuxiliary =
          (NewSize > OldSize || PreserveWritableAuxiliaryOnShrink) && !Existing.BusError &&
          FileEnd <= std::min(OldSize, NewSize) && Existing.AuxiliaryReadBacking &&
          Existing.AuxiliaryReadBacking->IsWritable() && !Existing.BackingOwner && !Existing.SharedFileChunk;
        if (Existing.BusError != ExpectedBusError ||
            (!Existing.BusError && !HasSameOwner(Existing.BackingOwner, Existing.SharedFileChunk) &&
             !PreserveWritableAuxiliary) ||
            (Existing.BusError && Existing.SharedFileChunk)) {
          return -EOPNOTSUPP;
        }
        if (PreserveWritableAuxiliary) {
          // The broker can refresh this view in place because the resize
          // keeps its entire valid span in the file.
          continue;
        }

        if (NewSize > OldSize) {
          if ((OldSize & GuestPageMask) != 0 && !Existing.BusError) {
            const std::uint64_t PartialPageFileOffset = OldSize & ~GuestPageMask;
            if (Existing.FileOffset <= PartialPageFileOffset && PartialPageFileOffset < FileEnd) {
              const std::uint64_t MappingOffset = PartialPageFileOffset - Existing.FileOffset;
              const std::uint64_t TailOffset = OldSize - PartialPageFileOffset;
              const std::uint64_t TailLength = GuestPageSize - TailOffset;
              if (Existing.Base > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
                  Existing.Base + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset) {
                return -EOVERFLOW;
              }
              Invalidations.push_back({Existing.Base + MappingOffset + TailOffset, TailLength});
            }
          }

          if (!Existing.BusError) {
            continue;
          }

          const std::uint64_t OverlayFileBegin = std::max(Existing.FileOffset, RoundedOldSize);
          const std::uint64_t OverlayFileEnd = std::min(FileEnd, RoundedNewSize);
          if (OverlayFileBegin >= OverlayFileEnd) {
            continue;
          }
          const int Result = PrepareFileGrowthOverlay(Existing, OverlayFileBegin, OverlayFileEnd, SharedFileBacking,
                                                      Overlays, CowRangesToClear);
          if (Result != 0) {
            return Result;
          }
          Invalidations.push_back({Existing.Base + (OverlayFileBegin - Existing.FileOffset), OverlayFileEnd - OverlayFileBegin});
          continue;
        }

        if ((NewSize & GuestPageMask) != 0 && !Existing.BusError) {
          const std::uint64_t PartialPageFileOffset = NewSize & ~GuestPageMask;
          if (Existing.FileOffset <= PartialPageFileOffset && PartialPageFileOffset < FileEnd) {
            const std::uint64_t MappingOffset = PartialPageFileOffset - Existing.FileOffset;
            const std::uint64_t TailOffset = NewSize - PartialPageFileOffset;
            if (Existing.Base > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
                Existing.Base + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset) {
              return -EOVERFLOW;
            }
            const std::uint64_t GuestTailAddress = Existing.Base + MappingOffset + TailOffset;
            Invalidations.push_back({GuestTailAddress, GuestPageSize - TailOffset});
          }
        }

        const std::uint64_t OverlayFileBegin = std::max(Existing.FileOffset, RoundedNewSize);
        if (Existing.BusError || FileEnd <= OverlayFileBegin) {
          continue;
        }
        const std::uint64_t OffsetInMapping = OverlayFileBegin - Existing.FileOffset;
        const std::uint64_t OverlayLength = Existing.Length - OffsetInMapping;
        const std::uint64_t GuestBackingBase = Existing.BackingBase.value_or(Existing.Base);
        if (GuestBackingBase > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping ||
            Existing.Base > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping) {
          return -EOVERFLOW;
        }

        const std::uint64_t HostOverlayAddress = GuestBackingBase + OffsetInMapping;
        if (HostOverlayAddress > std::numeric_limits<std::uintptr_t>::max() || OverlayLength > std::numeric_limits<std::size_t>::max() ||
            WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostOverlayAddress)),
                                     static_cast<std::size_t>(OverlayLength)) != 0) {
          return -EFAULT;
        }

        Mapping Overlay = Existing;
        Overlay.Base += OffsetInMapping;
        Overlay.Length = OverlayLength;
        Overlay.BackingBase = Overlay.Base;
        Overlay.BackingOwner.reset();
        Overlay.FileOffset = OverlayFileBegin;
        Overlay.BusError = true;
        Overlay.SharedFileChunk.reset();
        Overlay.PrivateFileImageOffset = 0;
        Overlays.push_back(std::move(Overlay));
        Invalidations.push_back({Existing.Base + OffsetInMapping, OverlayLength});
        continue;
      }
      if (!Existing.PrivateFileState || Existing.PrivateFileState->ObservedFileSize() != OldSize) {
        // The image did not observe this current size, so an external truncate
        // or stale mapping could have changed bytes/COW state behind us.
        return -EOPNOTSUPP;
      }
      if (Existing.Length == 0 || Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base ||
          Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.FileOffset ||
          Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.PrivateFileImageOffset ||
          Existing.PrivateFileImageOffset > Existing.PrivateFileState->Length() ||
          Existing.Length > Existing.PrivateFileState->Length() - Existing.PrivateFileImageOffset) {
        return -EOPNOTSUPP;
      }

      if (std::find(StatesToSync.begin(), StatesToSync.end(), Existing.PrivateFileState) == StatesToSync.end()) {
        StatesToSync.push_back(Existing.PrivateFileState);
      }

      const std::uint64_t FileEnd = Existing.FileOffset + Existing.Length;
      // Private file mappings are represented as an accessible prefix followed
      // by BusError regions, split at page-rounded EOF. A mismatch means another
      // context or an external ftruncate changed the file behind this snapshot.
      if (Existing.FileOffset < RoundedOldSize && FileEnd > RoundedOldSize) {
        return -EOPNOTSUPP;
      }
      const bool ExpectedBusError = Existing.FileOffset >= RoundedOldSize;
      if (Existing.BusError != ExpectedBusError) {
        return -EOPNOTSUPP;
      }

      if (NewSize < OldSize) {
        if ((NewSize & GuestPageMask) != 0) {
          const std::uint64_t PartialPageFileOffset = NewSize & ~GuestPageMask;
          if (!Existing.BusError && Existing.FileOffset <= PartialPageFileOffset && PartialPageFileOffset < FileEnd) {
            const std::uint64_t MappingOffset = PartialPageFileOffset - Existing.FileOffset;
            const std::uint64_t TailOffset = NewSize - PartialPageFileOffset;
            const std::uint64_t TailLength = GuestPageSize - TailOffset;
            const std::uint64_t GuestBackingBase = Existing.BackingBase.value_or(Existing.Base);
            if (Existing.Base > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
                Existing.Base + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset ||
                GuestBackingBase > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
                GuestBackingBase + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset ||
                Existing.PrivateFileImageOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
              return -EOVERFLOW;
            }

            const std::uint64_t GuestTailAddress = Existing.Base + MappingOffset + TailOffset;
            const std::uint64_t HostTailAddress = GuestBackingBase + MappingOffset + TailOffset;
            if (HostTailAddress > std::numeric_limits<std::uintptr_t>::max() || TailLength > std::numeric_limits<std::size_t>::max() ||
                WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostTailAddress)),
                                         static_cast<std::size_t>(TailLength)) != 0) {
              return -EFAULT;
            }

            PartialPageTails.push_back(
              {GuestTailAddress, HostTailAddress, TailLength, Existing.PrivateFileState, Existing.PrivateFileImageOffset + MappingOffset});
            Invalidations.push_back({GuestTailAddress, TailLength});
          }
        }

        const std::uint64_t OverlayFileBegin = std::max(Existing.FileOffset, RoundedNewSize);
        if (Existing.BusError || FileEnd <= OverlayFileBegin) {
          continue;
        }
        const std::uint64_t OffsetInMapping = OverlayFileBegin - Existing.FileOffset;
        const std::uint64_t OverlayLength = Existing.Length - OffsetInMapping;
        const std::uint64_t GuestBackingBase = Existing.BackingBase.value_or(Existing.Base);
        if (GuestBackingBase > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping ||
            Existing.Base > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping ||
            Existing.PrivateFileImageOffset > std::numeric_limits<std::uint64_t>::max() - OffsetInMapping) {
          return -EOVERFLOW;
        }

        Mapping Overlay = Existing;
        Overlay.Base += OffsetInMapping;
        Overlay.Length = OverlayLength;
        Overlay.BackingBase = GuestBackingBase + OffsetInMapping;
        Overlay.FileOffset = OverlayFileBegin;
        Overlay.BusError = true;
        Overlay.PrivateFileImageOffset = Existing.PrivateFileImageOffset + OffsetInMapping;
        Overlays.push_back(std::move(Overlay));
        CowRangesToClear.push_back({Existing.PrivateFileState, Existing.PrivateFileImageOffset + OffsetInMapping, OverlayLength,
                                    OverlayFileBegin});
        Invalidations.push_back({Existing.Base + OffsetInMapping, OverlayLength});
        continue;
      }

      if (NewSize > OldSize && ZeroNewlyExposedBytes && !Existing.BusError && (OldSize & GuestPageMask) != 0) {
        const std::uint64_t PartialPageFileOffset = OldSize & ~GuestPageMask;
        if (Existing.FileOffset <= PartialPageFileOffset && PartialPageFileOffset < FileEnd) {
          const std::uint64_t MappingOffset = PartialPageFileOffset - Existing.FileOffset;
          const std::uint64_t TailOffset = OldSize - PartialPageFileOffset;
          const std::uint64_t TailLength = GuestPageSize - TailOffset;
          const std::uint64_t GuestBackingBase = Existing.BackingBase.value_or(Existing.Base);
          if (Existing.Base > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
              Existing.Base + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset ||
              GuestBackingBase > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
              GuestBackingBase + MappingOffset > std::numeric_limits<std::uint64_t>::max() - TailOffset ||
              Existing.PrivateFileImageOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
            return -EOVERFLOW;
          }
          const std::uint64_t GuestTailAddress = Existing.Base + MappingOffset + TailOffset;
          const std::uint64_t HostTailAddress = GuestBackingBase + MappingOffset + TailOffset;
          if (HostTailAddress > std::numeric_limits<std::uintptr_t>::max() || TailLength > std::numeric_limits<std::size_t>::max() ||
              WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostTailAddress)),
                                       static_cast<std::size_t>(TailLength)) != 0) {
            return -EFAULT;
          }
          PartialPageTails.push_back({GuestTailAddress, HostTailAddress, TailLength, Existing.PrivateFileState,
                                      Existing.PrivateFileImageOffset + MappingOffset});
          Invalidations.push_back({GuestTailAddress, TailLength});
        }
      }

      if (Existing.FileOffset >= RoundedNewSize || FileEnd <= RoundedOldSize) {
        continue;
      }

      const std::uint64_t OverlayFileBegin = std::max(Existing.FileOffset, RoundedOldSize);
      const std::uint64_t OverlayFileEnd = std::min(FileEnd, RoundedNewSize);
      if (OverlayFileBegin >= OverlayFileEnd) {
        continue;
      }
      const std::uint64_t OffsetInMapping = OverlayFileBegin - Existing.FileOffset;
      const std::uint64_t OverlayLength = OverlayFileEnd - OverlayFileBegin;
      const int Result = PrepareFileGrowthOverlay(Existing, OverlayFileBegin, OverlayFileEnd, SharedFileBacking,
                                                  Overlays, CowRangesToClear);
      if (Result != 0) {
        return Result;
      }
      Invalidations.push_back({Existing.Base + OffsetInMapping, OverlayLength});
    }
    return 0;
  }

  template<typename Operation>
  uint64_t WithGuestPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, Operation&& HostOperation) {
    if (Frame == nullptr) {
      return ErrorResult(EFAULT);
    }

    FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
    char HostPath[PATH_MAX];
    const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
    if (PathError != 0) {
      return ErrorResult(PathError);
    }

    errno = 0;
    const int Result = HostOperation(HostPath);
    if (Result == -1) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return static_cast<uint64_t>(Result);
  }
} // namespace

namespace {
  template<typename HostOperation>
  uint64_t TruncateStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int32_t FD, int64_t Length,
                              bool IsPathDescriptor, HostOperation&& Operation) {
    if (Frame == nullptr) {
      return ErrorResult(EFAULT);
    }
    FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
    if (Handler == nullptr || Frame->Thread == nullptr) {
      return ErrorResult(EINVAL);
    }
    // ksys_ftruncate rejects negative lengths before looking up the fd. Do
    // this before duplicating it so EBADF cannot mask the required EINVAL.
    if (!IsPathDescriptor && Length < 0) {
      return ErrorResult(EINVAL);
    }

    const bool BorrowedManagedFD =
      !IsPathDescriptor && WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD);
    int StableFDNumber = FD;
    if (!BorrowedManagedFD) {
      // Duplicate first so the object inspected below is the same object passed
      // to the host operation, even if another guest thread closes and reuses FD.
      errno = 0;
      StableFDNumber = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
      if (StableFDNumber < 0) {
        return HostErrorResult();
      }
    }
    ScopedFileDescriptor StableFD {StableFDNumber, !BorrowedManagedFD};

    if (Length < 0) {
      return Operation(StableFD.Get(), Length);
    }

    struct stat InitialFileStatus {};
    errno = 0;
    if (::fstat(StableFD.Get(), &InitialFileStatus) != 0) {
      return HostErrorResult();
    }

    bool HasWriteMode = true;
    if (S_ISREG(InitialFileStatus.st_mode) && !IsPathDescriptor) {
      errno = 0;
      const int FileFlags = ::fcntl(StableFD.Get(), F_GETFL);
      if (FileFlags < 0) {
        return HostErrorResult();
      }
      HasWriteMode = (FileFlags & O_ACCMODE) != O_RDONLY;
#ifdef O_PATH
      HasWriteMode &= (FileFlags & O_PATH) == 0;
#endif
    }
    if (!S_ISREG(InitialFileStatus.st_mode) || !HasWriteMode) {
      // Preserve the corresponding host syscall's descriptor/type error before
      // doing any address-space preparation.
      if (BorrowedManagedFD && !WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(StableFD.Get())) {
        return ErrorResult(ESTALE);
      }
      return Operation(StableFD.Get(), Length);
    }

    struct OperationContext {
      std::remove_reference_t<HostOperation>* Operation;
      std::int64_t Length;
      bool RequireManagedFileIdentity;
    } Context {&Operation, Length, BorrowedManagedFD};
    const auto CallOperation = [](int StableFD, void* Opaque) noexcept -> std::uint64_t {
      auto* OperationContext = static_cast<struct OperationContext*>(Opaque);
      if (OperationContext->RequireManagedFileIdentity &&
          !WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(StableFD)) {
        return ErrorResult(ESTALE);
      }
      return (*OperationContext->Operation)(StableFD, OperationContext->Length);
    };
    return WafexMutateStableFile(Frame, Handler, StableFD.Get(), static_cast<std::uint64_t>(Length), GuestFileSizePolicy::SetExact,
                                   0, 0, CallOperation, &Context);
  }
} // namespace

int WafexPrepareFileByteMutationPlan(
  std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings, const struct stat& FileStatus,
  std::uint64_t FileOffset, std::uint64_t Length, bool ClampPrivateRangesToEOF, GuestFileByteMutationPlan& Plan) noexcept {
  Plan.PrivateRanges.clear();
  Plan.CodeInvalidations.clear();
  if (Length == 0) {
    return 0;
  }
  if (Length > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return -EOVERFLOW;
  }
  if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
    return -EOPNOTSUPP;
  }

  const std::uint64_t FileEnd = FileOffset + Length;
  const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
  const std::uint64_t PrivateEnd = ClampPrivateRangesToEOF ? std::min(FileEnd, FileSize) : FileEnd;
  const std::uint64_t Device = static_cast<std::uint64_t>(FileStatus.st_dev);
  const std::uint64_t Inode = static_cast<std::uint64_t>(FileStatus.st_ino);

  GuestFileByteMutationPlan Candidate;
  const int CodeRangeResult = CollectSharedFileCodeInvalidationRanges(CurrentMappings, Device, Inode, FileOffset, Length,
                                                                      Candidate.CodeInvalidations);
  if (CodeRangeResult != 0) {
    return CodeRangeResult;
  }

  if (FileOffset < PrivateEnd) {
    try {
      Candidate.PrivateRanges.reserve(CurrentMappings.size());
      for (const auto& Existing : CurrentMappings) {
        if (Existing.Shared || Existing.BusError || !Existing.PrivateFileState || !IsSameRegularFile(Existing, FileStatus)) {
          continue;
        }
        if (Existing.Length == 0 || Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base ||
            Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.FileOffset ||
            Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.PrivateFileImageOffset ||
            Existing.PrivateFileImageOffset > Existing.PrivateFileState->Length() ||
            Existing.Length > Existing.PrivateFileState->Length() - Existing.PrivateFileImageOffset) {
          return -EOPNOTSUPP;
        }

        const std::uint64_t MappingFileEnd = Existing.FileOffset + Existing.Length;
        const std::uint64_t OverlapBegin = std::max(FileOffset, Existing.FileOffset);
        const std::uint64_t OverlapEnd = std::min(PrivateEnd, MappingFileEnd);
        if (OverlapBegin >= OverlapEnd) {
          continue;
        }

        const std::uint64_t MappingOffset = OverlapBegin - Existing.FileOffset;
        const std::uint64_t OverlapLength = OverlapEnd - OverlapBegin;
        const std::uint64_t HostBackingBase = Existing.BackingBase.value_or(Existing.Base);
        if (Existing.Base > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
            HostBackingBase > std::numeric_limits<std::uint64_t>::max() - MappingOffset ||
            Existing.PrivateFileImageOffset > std::numeric_limits<std::uint64_t>::max() - MappingOffset) {
          return -EOVERFLOW;
        }

        const std::uint64_t GuestBase = Existing.Base + MappingOffset;
        const std::uint64_t HostBase = HostBackingBase + MappingOffset;
        const std::uint64_t ImageOffset = Existing.PrivateFileImageOffset + MappingOffset;
        if (HostBase > std::numeric_limits<std::uintptr_t>::max() ||
            OverlapLength - 1 > std::numeric_limits<std::uintptr_t>::max() - HostBase ||
            OverlapLength > std::numeric_limits<std::uint64_t>::max() - HostBase ||
            OverlapLength > std::numeric_limits<std::size_t>::max() ||
            WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostBase)),
                                     static_cast<std::size_t>(OverlapLength)) != 0) {
          return -EFAULT;
        }

        Candidate.PrivateRanges.push_back(
          {OverlapBegin, GuestBase, HostBase, ImageOffset, OverlapLength, Existing.PrivateFileState, Existing.BackingOwner});
        if ((Existing.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0) {
          Candidate.CodeInvalidations.push_back({GuestBase, OverlapLength, OverlapBegin - FileOffset});
        }
      }
    } catch (const std::bad_alloc&) {
      return -ENOMEM;
    } catch (const std::length_error&) {
      return -ENOMEM;
    }
  }

  Plan = std::move(Candidate);
  return 0;
}

void WafexApplyFileByteMutation(
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace,
  std::span<const std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedChunks,
  const GuestFileByteMutationPlan& Plan, const GuestFileByteMutation& Mutation, std::uint64_t ActualLength) noexcept {
  if (AddressSpace == nullptr || Mutation.Length == 0 || ActualLength == 0 ||
      (Mutation.Kind != GuestFileByteMutationKind::Zero && Mutation.Kind != GuestFileByteMutationKind::Copy)) {
    return;
  }
  ActualLength = std::min(ActualLength, Mutation.Length);
  if (Mutation.Kind == GuestFileByteMutationKind::Copy && Mutation.Source.size() < ActualLength) {
    return;
  }
  if (ActualLength > std::numeric_limits<std::uint64_t>::max() - Mutation.FileOffset) {
    return;
  }
  const std::uint64_t MutationEnd = Mutation.FileOffset + ActualLength;

  auto& SharedBacking = AddressSpace->GetSharedFileBacking();
  if (!SharedChunks.empty()) {
    if (Mutation.Kind == GuestFileByteMutationKind::Zero) {
      SharedBacking.ZeroInitializedRange(SharedChunks, Mutation.FileOffset, MutationEnd);
    } else {
      SharedBacking.UpdateInitializedBytes(SharedChunks, Mutation.FileOffset, Mutation.Source.first(static_cast<std::size_t>(ActualLength)));
    }
  }

  for (const GuestFilePrivateMutationRange& Range : Plan.PrivateRanges) {
    if (!Range.PrivateFileState || Range.Length == 0 || Range.Length > std::numeric_limits<std::uint64_t>::max() - Range.FileOffset) {
      continue;
    }
    const std::uint64_t RangeEnd = Range.FileOffset + Range.Length;
    const std::uint64_t CopyBegin = std::max(Mutation.FileOffset, Range.FileOffset);
    const std::uint64_t CopyEnd = std::min(MutationEnd, RangeEnd);
    if (CopyBegin >= CopyEnd) {
      continue;
    }

    std::uint64_t RangeOffset = CopyBegin - Range.FileOffset;
    std::uint64_t ImageOffset = Range.ImageOffset + RangeOffset;
    std::uint64_t MutationOffset = CopyBegin - Mutation.FileOffset;
    std::uint64_t Remaining = CopyEnd - CopyBegin;
    while (Remaining != 0) {
      const std::uint64_t ImagePageOffset = ImageOffset & ~GuestPageMask;
      const std::uint64_t BytesToPageEnd = GuestPageSize - (ImageOffset & GuestPageMask);
      const std::uint64_t Amount = std::min(Remaining, BytesToPageEnd);
      if (!Range.PrivateFileState->IsCowPage(ImagePageOffset)) {
        if (Range.HostBase > std::numeric_limits<std::uint64_t>::max() - RangeOffset ||
            Range.HostBase + RangeOffset > std::numeric_limits<std::uintptr_t>::max()) {
          return;
        }
        const std::uint64_t HostAddress = Range.HostBase + RangeOffset;
        auto* Destination = reinterpret_cast<void*>(static_cast<std::uintptr_t>(HostAddress));
        if (Mutation.Kind == GuestFileByteMutationKind::Zero) {
          std::memset(Destination, 0, static_cast<std::size_t>(Amount));
        } else {
          const auto* Source = Mutation.Source.data() + static_cast<std::size_t>(MutationOffset);
          std::memcpy(Destination, Source, static_cast<std::size_t>(Amount));
        }
      }
      RangeOffset += Amount;
      ImageOffset += Amount;
      MutationOffset += Amount;
      Remaining -= Amount;
    }
  }
}

std::uint64_t WafexMutateStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                      std::uint64_t RequestedSize, GuestFileSizePolicy SizePolicy, std::uint64_t ZeroBegin,
                                      std::uint64_t ZeroEnd, GuestFileMutationOperation Operation, void* Opaque,
                                      GuestFileMutationRangeResolver ResolveCacheRange) {
  constexpr std::uint64_t MaxFileSize = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Handler == nullptr || Frame->Thread == nullptr || StableFD < 0 || Operation == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (RequestedSize > MaxFileSize || ZeroBegin > ZeroEnd || ZeroEnd > MaxFileSize) {
    return ErrorResult(EOVERFLOW);
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr) {
    return Operation(StableFD, Opaque);
  }

  auto* Thread = Frame->Thread;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
  std::vector<GuestInvalidationRange> Invalidations;
  std::vector<PartialPageTail> PartialPageTails;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedFileChunks;
  GuestFileByteMutationPlan ByteMutationPlan;
  std::vector<CowPageRange> CowRangesToClear;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>> StatesToSync;
  std::shared_ptr<const void> RetiredSnapshot;
  std::uint64_t Result {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    struct stat FileStatus {};
    errno = 0;
    if (::fstat(StableFD, &FileStatus) != 0) {
      return HostErrorResult();
    }
    if (FileStatus.st_size < 0) {
      return ErrorResult(EOPNOTSUPP);
    }
    const std::uint64_t OldSize = static_cast<std::uint64_t>(FileStatus.st_size);
    std::uint64_t NewSize {};
    switch (SizePolicy) {
    case GuestFileSizePolicy::SetExact:
      NewSize = RequestedSize;
      break;
    case GuestFileSizePolicy::GrowAtLeast:
      NewSize = std::max(OldSize, RequestedSize);
      break;
    case GuestFileSizePolicy::PreserveCurrent:
      NewSize = OldSize;
      break;
    }

    try {
      const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
      if (CaptureResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CaptureResult));
      }
      if (CurrentMappings.size() > std::numeric_limits<std::size_t>::max() / 2) {
        return ErrorResult(ENOMEM);
      }
      Overlays.reserve(CurrentMappings.size());
      Invalidations.reserve(CurrentMappings.size() * 2);
      PartialPageTails.reserve(CurrentMappings.size());
      CowRangesToClear.reserve(CurrentMappings.size());
      StatesToSync.reserve(CurrentMappings.size());
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    const bool HasMatchingFileMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return IsSameRegularFile(Existing, FileStatus);
    });
    bool ZeroNewlyExposedBytes = true;
    if (HasMatchingFileMappings && NewSize > OldSize) {
      // Generic filesystems zero the old partial EOF page when growth makes
      // its tail visible. shmem intentionally preserves dirty bytes there.
      struct statfs FilesystemStatus {};
      errno = 0;
      if (::fstatfs(StableFD, &FilesystemStatus) != 0) {
        return HostErrorResult();
      }
      ZeroNewlyExposedBytes = static_cast<unsigned long>(FilesystemStatus.f_type) != TMPFS_MAGIC;
    }

    int PrepareResult {};
    try {
      PrepareResult = PrepareFileSizeMappings(FileStatus, NewSize, CurrentMappings, Overlays, Invalidations,
                                              PartialPageTails, AddressSpace->GetSharedFileBacking(), CowRangesToClear, StatesToSync,
                                              ZeroNewlyExposedBytes);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }
    if (PrepareResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(PrepareResult));
    }

    if (ResolveCacheRange != nullptr) {
      const int RangeResult = ResolveCacheRange(StableFD, OldSize, Opaque, ZeroBegin, ZeroEnd);
      if (RangeResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(RangeResult));
      }
      if (ZeroBegin > ZeroEnd || ZeroEnd > MaxFileSize) {
        return ErrorResult(EOVERFLOW);
      }
    }

    const bool HasMatchingSharedMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return Existing.Shared && IsSameRegularFile(Existing, FileStatus);
    });

    std::uint64_t RoundedNewSize {};
    if (!RoundGuestFileSize(NewSize, RoundedNewSize)) {
      return ErrorResult(EOVERFLOW);
    }
    if (HasMatchingSharedMappings) {
      const int CollectResult = AddressSpace->GetSharedFileBacking().CollectFileChunks(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CollectResult));
      }
    }

    if (ZeroBegin < ZeroEnd) {
      const int PlanResult = WafexPrepareFileByteMutationPlan(
        CurrentMappings, FileStatus, ZeroBegin, ZeroEnd - ZeroBegin, false, ByteMutationPlan);
      if (PlanResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(PlanResult));
      }
      try {
        for (const auto& Range : ByteMutationPlan.CodeInvalidations) {
          Invalidations.push_back({Range.GuestBase, Range.Length});
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    }

    FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
    if (!Overlays.empty()) {
      const int AddressPrepareResult = AddressSpace->PrepareCurrentOverlays(Overlays, false, Prepared);
      if (AddressPrepareResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(AddressPrepareResult));
      }
    }

    // Keep the VMA transaction lock above so the captured mappings and their
    // owners remain stable, but do not hold the global guest-memory guard over
    // a host file operation: it may block or re-enter this address space.
    Result = Operation(StableFD, Opaque);
    if (static_cast<std::int64_t>(Result) < 0) {
      return Result;
    }

    {
      // Serialize the post-operation COW decisions, tail zeroing, metadata
      // update and map publication against guest accesses. Recheck COW state
      // here because guest stores may have run while Operation was in flight.
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      for (const PartialPageTail& Tail : PartialPageTails) {
        if (!Tail.PrivateFileState->IsCowPage(Tail.PrivateFileImageOffset)) {
          std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Tail.HostAddress)), 0, static_cast<std::size_t>(Tail.Length));
        }
      }
      AddressSpace->GetSharedFileBacking().CommitFileSizeChange(SharedFileChunks, OldSize, NewSize, RoundedNewSize,
                                                                ZeroNewlyExposedBytes);
      if (ZeroBegin < ZeroEnd) {
        const GuestFileByteMutation Mutation {GuestFileByteMutationKind::Zero, ZeroBegin, ZeroEnd - ZeroBegin, {}};
        WafexApplyFileByteMutation(AddressSpace, SharedFileChunks, ByteMutationPlan, Mutation, Mutation.Length);
      }
      for (const CowPageRange& Range : CowRangesToClear) {
        Range.PrivateFileState->ClearCowRange(Range.ImageOffset, Range.Length);
      }
      for (const auto& State : StatesToSync) {
        State->SetObservedFileSize(NewSize);
      }

      if (!Overlays.empty()) {
        const int PublishResult = AddressSpace->PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, MemoryGuard);
        if (PublishResult != 0) {
          ERROR_AND_DIE_FMT("Wasm file-size change lost its prepared address-space owner");
        }
      }
    }
  }

  for (const auto& Range : Invalidations) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, Range.Base, Range.Length, false);
  }
  return Result;
}

std::uint64_t WafexPositionedWriteStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                               const GuestFilePositionedWrite& Write,
                                               GuestFilePositionedWriteOperation Operation, void* Opaque) {
  constexpr std::uint64_t MaxFileSize = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (StableFD < 0 || Operation == nullptr || Write.Length > Write.Source.size()) {
    return ErrorResult(EINVAL);
  }
  if (Write.OffsetIsKnown && Write.Length > std::numeric_limits<std::uint64_t>::max() - Write.FileOffset) {
    return ErrorResult(EOVERFLOW);
  }
  if (Handler == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EINVAL);
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr) {
    errno = 0;
    const ssize_t Result = Operation(StableFD, Opaque);
    if (Result < 0) {
      return HostErrorResult();
    }
    return static_cast<std::uint64_t>(Result) <= Write.Length ? static_cast<std::uint64_t>(Result) : ErrorResult(EIO);
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> MutationMappings;
  std::vector<GuestInvalidationRange> MappingInvalidations;
  std::vector<PartialPageTail> PartialPageTails;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedFileChunks;
  GuestFileByteMutationPlan ByteMutationPlan;
  std::vector<CowPageRange> CowRangesToClear;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>> StatesToSync;
  std::shared_ptr<const void> RetiredSnapshot;
  std::uint64_t HostResultBits {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    PreparedGrowthCacheRollback GrowthCacheRollback;

    bool IsAppend = false;
    if (Write.OffsetIsKnown && !Write.HasRWFAppend && !Write.HasRWFNoAppend) {
      errno = 0;
      const int FileFlags = ::fcntl(StableFD, F_GETFL);
      if (FileFlags < 0) {
        return HostErrorResult();
      }
      IsAppend = (FileFlags & O_APPEND) != 0;
    }
    if (!Write.OffsetIsKnown || Write.HasRWFAppend || IsAppend) {
      // Preserve the host operation's append behavior. Its actual offset is
      // not available to this adapter, so it cannot safely update mapped-file
      // cache aliases using the requested offset.
      errno = 0;
      const ssize_t Result = Operation(StableFD, Opaque);
      if (Result < 0) {
        return HostErrorResult();
      }
      if (static_cast<std::uint64_t>(Result) > Write.Length) {
        return ErrorResult(EIO);
      }
      return static_cast<std::uint64_t>(Result);
    }

    struct stat FileStatus {};
    errno = 0;
    if (::fstat(StableFD, &FileStatus) != 0) {
      return HostErrorResult();
    }
    if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      errno = 0;
      const ssize_t Result = Operation(StableFD, Opaque);
      if (Result < 0) {
        return HostErrorResult();
      }
      return static_cast<std::uint64_t>(Result) <= Write.Length ? static_cast<std::uint64_t>(Result) : ErrorResult(EIO);
    }
    const std::uint64_t OldSize = static_cast<std::uint64_t>(FileStatus.st_size);
    const std::uint64_t RequestedEnd = Write.FileOffset + Write.Length;
    const std::uint64_t MaximumWriteEOF = std::min(RequestedEnd, MaxFileSize);
    const std::uint64_t NewSize = std::max(OldSize, MaximumWriteEOF);
    std::uint64_t RoundedOldSize {};
    std::uint64_t RoundedMaximumSize {};
    if (!RoundGuestFileSize(OldSize, RoundedOldSize) || !RoundGuestFileSize(NewSize, RoundedMaximumSize)) {
      return ErrorResult(EOVERFLOW);
    }

    bool HasMatchingInode {};
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      HasMatchingInode = AddressSpace->HasRegularFileMappingForInodeLocked(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), MemoryGuard);
    }
    if (!HasMatchingInode) {
      errno = 0;
      const ssize_t Result = Operation(StableFD, Opaque);
      if (Result < 0) {
        return HostErrorResult();
      }
      return static_cast<std::uint64_t>(Result) <= Write.Length ? static_cast<std::uint64_t>(Result) : ErrorResult(EIO);
    }

    const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
    if (CaptureResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(CaptureResult));
    }

    if (NewSize > OldSize) {
      GrowthCacheRollback.Arm(AddressSpace->GetSharedFileBacking(), static_cast<std::uint64_t>(FileStatus.st_dev),
                              static_cast<std::uint64_t>(FileStatus.st_ino), RoundedOldSize, RoundedMaximumSize);
    }
    try {
      const std::size_t MappingCount = CurrentMappings.size();
      if (MappingCount > std::numeric_limits<std::size_t>::max() / 2) {
        return ErrorResult(ENOMEM);
      }
      Overlays.reserve(MappingCount);
      MappingInvalidations.reserve(MappingCount * 2);
      PartialPageTails.reserve(MappingCount);
      CowRangesToClear.reserve(MappingCount);
      StatesToSync.reserve(MappingCount);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    const bool HasMatchingFileMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return IsSameRegularFile(Existing, FileStatus);
    });
    bool ZeroNewlyExposedBytes = true;
    if (NewSize > OldSize && HasMatchingFileMappings) {
      struct statfs FilesystemStatus {};
      errno = 0;
      if (::fstatfs(StableFD, &FilesystemStatus) != 0) {
        return HostErrorResult();
      }
      ZeroNewlyExposedBytes = static_cast<unsigned long>(FilesystemStatus.f_type) != TMPFS_MAGIC;
    }

    if (NewSize > OldSize) {
      int PrepareResult {};
      try {
        PrepareResult = PrepareFileSizeMappings(FileStatus, NewSize, CurrentMappings, Overlays, MappingInvalidations,
                                                PartialPageTails, AddressSpace->GetSharedFileBacking(), CowRangesToClear,
                                                StatesToSync, ZeroNewlyExposedBytes);
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
      if (PrepareResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(PrepareResult));
      }
    }

    FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
    const bool HasPreparedOverlays = NewSize > OldSize && !Overlays.empty();
    if (HasPreparedOverlays) {
      const int PrepareResult = AddressSpace->PrepareCurrentFileGrowthOverlays(
        Overlays, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino),
        RoundedOldSize, RoundedMaximumSize, Prepared);
      if (PrepareResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(PrepareResult));
      }
    }

    try {
      if (CurrentMappings.size() > std::numeric_limits<std::size_t>::max() - Overlays.size()) {
        return ErrorResult(ENOMEM);
      }
      MutationMappings.reserve(CurrentMappings.size() + Overlays.size());
      MutationMappings.insert(MutationMappings.end(), CurrentMappings.begin(), CurrentMappings.end());
      MutationMappings.insert(MutationMappings.end(), Overlays.begin(), Overlays.end());
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    const int PlanResult = WafexPrepareFileByteMutationPlan(MutationMappings, FileStatus, Write.FileOffset, Write.Length, false,
                                                              ByteMutationPlan);
    if (PlanResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(PlanResult));
    }

    const bool HasMatchingSharedMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return Existing.Shared && IsSameRegularFile(Existing, FileStatus);
    });
    if (HasMatchingSharedMappings) {
      const int CollectResult = AddressSpace->GetSharedFileBacking().CollectFileChunks(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CollectResult));
      }
    }

    errno = 0;
    const ssize_t HostResult = Operation(StableFD, Opaque);
    if (HostResult < 0) {
      return HostErrorResult();
    }
    if (static_cast<std::uint64_t>(HostResult) > Write.Length) {
      return ErrorResult(EIO);
    }
    if (HostResult == 0) {
      return static_cast<std::uint64_t>(HostResult);
    }

    const std::uint64_t ActualLength = static_cast<std::uint64_t>(HostResult);
    if (ActualLength > std::numeric_limits<std::uint64_t>::max() - Write.FileOffset) {
      std::abort();
    }
    const std::uint64_t ActualSize = std::max(OldSize, Write.FileOffset + ActualLength);
    std::uint64_t RoundedActualSize {};
    if (!RoundGuestFileSize(ActualSize, RoundedActualSize) || RoundedActualSize > RoundedMaximumSize) {
      std::abort();
    }

    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      if (HasPreparedOverlays) {
        AddressSpace->FinalizePreparedFileGrowth(Prepared, RoundedActualSize, MemoryGuard);
      }
      if (ZeroNewlyExposedBytes && ActualSize > OldSize) {
        const std::uint64_t ActualGrowth = ActualSize - OldSize;
        for (const PartialPageTail& Tail : PartialPageTails) {
          const std::uint64_t ClearLength = std::min(Tail.Length, ActualGrowth);
          if (ClearLength != 0 && !Tail.PrivateFileState->IsCowPage(Tail.PrivateFileImageOffset)) {
            std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Tail.HostAddress)), 0,
                        static_cast<std::size_t>(ClearLength));
          }
        }
      }
      if (HasMatchingSharedMappings) {
        AddressSpace->GetSharedFileBacking().CommitFileSizeChange(SharedFileChunks, OldSize, ActualSize, RoundedActualSize,
                                                                  ZeroNewlyExposedBytes);
      }
      for (const CowPageRange& Range : CowRangesToClear) {
        if (Range.FileOffset < RoundedActualSize) {
          const std::uint64_t ClearLength = std::min(Range.Length, RoundedActualSize - Range.FileOffset);
          Range.PrivateFileState->ClearCowRange(Range.ImageOffset, ClearLength);
        }
      }
      for (const auto& State : StatesToSync) {
        State->SetObservedFileSize(ActualSize);
      }

      const GuestFileByteMutation Mutation {GuestFileByteMutationKind::Copy, Write.FileOffset, Write.Length, Write.Source};
      WafexApplyFileByteMutation(AddressSpace, SharedFileChunks, ByteMutationPlan, Mutation, ActualLength);
      if (HasPreparedOverlays) {
        const int PublishResult = AddressSpace->PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, MemoryGuard);
        if (PublishResult != 0) {
          std::abort();
        }
      }
      if (NewSize > OldSize) {
        GrowthCacheRollback.ResetSuffix(RoundedActualSize, MemoryGuard);
      }
    }
    HostResultBits = static_cast<std::uint64_t>(HostResult);
  }

  InvalidateSharedFileCodeRanges(Handler, Frame->Thread, ByteMutationPlan.CodeInvalidations, HostResultBits);
  for (const auto& Range : MappingInvalidations) {
    Handler->InvalidateCodeRangeIfNecessary(Frame->Thread, Range.Base, Range.Length, false);
  }
  return HostResultBits;
}

using UnpositionedWritePreparation = int (*)(
    const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> &, void *) noexcept;

static void ReadBackFileBytes(int FD, std::uint64_t Offset, std::span<std::byte> Bytes, const char* Operation) {
  while (!Bytes.empty()) {
    errno = 0;
    const ssize_t Result = ::pread(FD, Bytes.data(), Bytes.size(), static_cast<off_t>(Offset));
    if (Result < 0 && errno == EINTR) {
      continue;
    }
    if (Result <= 0) {
      ERROR_AND_DIE_FMT("Wasm {} committed bytes but mapped-file readback failed: errno={}", Operation,
                        Result == 0 ? EIO : errno);
    }
    const auto Read = static_cast<std::size_t>(Result);
    Bytes = Bytes.subspan(Read);
    Offset += Read;
  }
}

static void ReadBackMappedFileBytes(
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace, int ReadableFD, std::span<const FileTransferRange> Ranges,
  std::uint64_t FileSize, std::span<const std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedChunks,
  const GuestFileByteMutationPlan& ByteMutationPlan, const char* Operation) {
  std::array<std::byte, GuestPageSize> Buffer {};
  for (const auto& Range : Ranges) {
    std::uint64_t Offset = Range.Begin;
    const std::uint64_t End = std::min(Range.End, FileSize);
    while (Offset < End) {
      const auto Amount = static_cast<std::size_t>(std::min(End - Offset, GuestPageSize - (Offset & GuestPageMask)));
      ReadBackFileBytes(ReadableFD, Offset, std::span<std::byte> {Buffer.data(), Amount}, Operation);
      const std::span<const std::byte> Bytes {Buffer.data(), Amount};
      {
        FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
        AddressSpace->GetSharedFileBacking().MergeInitializedBytesPreservingDirty(SharedChunks, Offset, Bytes);
        const GuestFileByteMutation Mutation {GuestFileByteMutationKind::Copy, Offset, Amount, Bytes};
        WafexApplyFileByteMutation(AddressSpace, {}, ByteMutationPlan, Mutation, Amount);
      }
      Offset += Amount;
    }
  }
}

static void MergeFileTransferRanges(std::vector<FileTransferRange>& Ranges) {
  std::sort(Ranges.begin(), Ranges.end(), [](const auto& Left, const auto& Right) {
    return Left.Begin < Right.Begin || (Left.Begin == Right.Begin && Left.End < Right.End);
  });
  std::size_t Count {};
  for (const FileTransferRange& Range : Ranges) {
    if (Count != 0 && Range.Begin <= Ranges[Count - 1].End) {
      Ranges[Count - 1].End = std::max(Ranges[Count - 1].End, Range.End);
    } else {
      Ranges[Count++] = Range;
    }
  }
  Ranges.resize(Count);
}

struct MappedFileRefresh {
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> Chunks;
  std::shared_ptr<const void> RetiredSnapshot;
  GuestFileByteMutationPlan Plan;
  std::uint64_t CoveredLength {};
  std::vector<SharedFileCodeInvalidationRange> ManagedFileCodeInvalidations;
  std::uint64_t ManagedFileCoveredLength {};
};

// The caller holds the VMA lock and supplies the current mappings. Refresh
// retains backing until the caller unlocks and invalidates translated code.
static void RefreshMappedFileLocked(FEXCore::Core::CpuStateFrame* Frame, int DestinationFD, std::uint64_t Begin,
                                    std::uint64_t End, std::uint64_t PreviousSize,
                                    std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings,
                                    MappedFileRefresh& Refresh, const char* Operation,
                                    bool SkipManagedAuxiliaryReadback = false);
static bool IsManagedWritableAuxiliaryFileMapping(
    const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping,
    const struct stat& FileStatus) noexcept;

static void InvalidateMappedFileRefresh(SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                       const MappedFileRefresh& Refresh) {
  InvalidateSharedFileCodeRanges(Handler, Thread, Refresh.Plan.CodeInvalidations, Refresh.CoveredLength);
  InvalidateSharedFileCodeRanges(Handler, Thread, Refresh.ManagedFileCodeInvalidations,
                                 Refresh.ManagedFileCoveredLength);
  for (const auto& Overlay : Refresh.Overlays) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, Overlay.Base, Overlay.Length, false);
  }
}

static std::uint64_t UnpositionedWriteStableFile(
    FEXCore::Core::CpuStateFrame *Frame, SyscallHandler *Handler, int StableFD,
    std::uint64_t Length, GuestFilePositionedWriteOperation Operation,
    void *Opaque, UnpositionedWritePreparation Prepare = nullptr) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (StableFD < 0 || Operation == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (Handler == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EINVAL);
  }

  const auto CallOperationOnce = [&]() noexcept -> std::uint64_t {
    errno = 0;
    const ssize_t Result = Operation(StableFD, Opaque);
    if (Result < 0) {
      return HostErrorResult();
    }
    if (static_cast<std::uint64_t>(Result) > Length) {
      return ErrorResult(EIO);
    }
    return static_cast<std::uint64_t>(Result);
  };

  auto *AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr || Length == 0 ||
      !IsSoftwareAddressSpaceEnabled(Frame)) {
    return CallOperationOnce();
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FileTransferRange> ReadbackRanges;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>>
      StatesToSync;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>>
      SharedFileChunks;
  GuestFileByteMutationPlan ByteMutationPlan;
  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> ReadbackSource;
  std::uint64_t OldSize{};
  bool HasMatchingSharedMappings{};
  MappedFileRefresh GrowthRefresh;

  const std::uint64_t HostResultBits = [&]() -> std::uint64_t {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(
        Handler->VMATracking.Mutex, Frame->Thread);

    // Preserve descriptor/type error ordering: if this isn't an ordinary
    // writable regular file (or has no mapped inode when Prepare == nullptr),
    // let the actual syscall report its own result without extra fcntl calls.
    struct stat FileStatus {};
    errno = 0;
    if (::fstat(StableFD, &FileStatus) != 0 || !S_ISREG(FileStatus.st_mode) ||
        FileStatus.st_size < 0) {
      return CallOperationOnce();
    }
    OldSize = static_cast<std::uint64_t>(FileStatus.st_size);

    if (Prepare == nullptr) {
      bool HasMatchingInode {};
      {
        FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
        HasMatchingInode = AddressSpace->HasRegularFileMappingForInodeLocked(
          static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), MemoryGuard);
      }
      if (!HasMatchingInode) {
        return CallOperationOnce();
      }
    }

    errno = 0;
    const int FileFlags = ::fcntl(StableFD, F_GETFL);
    if (FileFlags < 0 || (FileFlags & O_ACCMODE) == O_RDONLY
#ifdef O_PATH
        || (FileFlags & O_PATH) != 0
#endif
    ) {
      return CallOperationOnce();
    }

    const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
    if (CaptureResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(CaptureResult));
    }
    if (Prepare != nullptr) {
      const int Error = Prepare(CurrentMappings, Opaque);
      if (Error != 0) {
        return ErrorResult(Error);
      }
    }

    const bool HasBusErrorMapping = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Mapping) {
      return Mapping.BusError && IsSameRegularFile(Mapping, FileStatus);
    });
    if (HasBusErrorMapping) {
      // Ask the host to resolve the actual write position, including append.
      // Only bytes below the old EOF can be written back before this operation.
      const auto FlushResult = WafexWriteBackSharedFileRange(CurrentMappings, static_cast<std::uint64_t>(FileStatus.st_dev),
        static_cast<std::uint64_t>(FileStatus.st_ino), 0, OldSize, false);
      if (FlushResult != 0) {
        return FlushResult;
      }
      const auto Result = CallOperationOnce();
      if (Result > 0 && !HasSyscallError(Result)) {
        RefreshMappedFileLocked(Frame, StableFD, 0, std::numeric_limits<std::uint64_t>::max(), OldSize, CurrentMappings,
                                GrowthRefresh, "unpositioned write");
      }
      return Result;
    }

    bool HasMatchingMappings{};
    std::uint64_t MinimumFileOffset = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t MaximumFileEnd{};
    for (const auto &Mapping : CurrentMappings) {
      if (!IsSameRegularFile(Mapping, FileStatus)) {
        continue;
      }
      HasMatchingMappings = true;
      if (Mapping.Length == 0 ||
          Mapping.Length >
              std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset ||
          Mapping.Length >
              std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return CallOperationOnce();
      }
      if ((Mapping.Shared && !Mapping.SharedFileChunk) ||
          (!Mapping.Shared && !Mapping.PrivateFileState)) {
        return CallOperationOnce();
      }
      MinimumFileOffset = std::min(MinimumFileOffset, Mapping.FileOffset);
      MaximumFileEnd =
          std::max(MaximumFileEnd, Mapping.FileOffset + Mapping.Length);
      HasMatchingSharedMappings |= Mapping.Shared;

      if (!ReadbackSource && Mapping.FileSource &&
          Mapping.FileSource->GetFileDescriptor() >= 0) {
        errno = 0;
        const int SourceFlags =
            ::fcntl(Mapping.FileSource->GetFileDescriptor(), F_GETFL);
        if (SourceFlags >= 0 && (SourceFlags & O_ACCMODE) != O_WRONLY
#ifdef O_PATH
            && (SourceFlags & O_PATH) == 0
#endif
#ifdef O_DIRECT
            && (SourceFlags & O_DIRECT) == 0
#endif
        ) {
          ReadbackSource = Mapping.FileSource;
        }
      }
    }
    if (!HasMatchingMappings) {
      return CallOperationOnce();
    }
    if (MinimumFileOffset == std::numeric_limits<std::uint64_t>::max() ||
        MaximumFileEnd <= MinimumFileOffset || !ReadbackSource ||
        ReadbackSource->GetDevice() !=
            static_cast<std::uint64_t>(FileStatus.st_dev) ||
        ReadbackSource->GetInode() !=
            static_cast<std::uint64_t>(FileStatus.st_ino)) {
      return CallOperationOnce();
    }

    try {
      ReadbackRanges.reserve(CurrentMappings.size());
      StatesToSync.reserve(CurrentMappings.size());
    } catch (const std::bad_alloc &) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error &) {
      return ErrorResult(ENOMEM);
    }

    for (const auto &Mapping : CurrentMappings) {
      if (!IsSameRegularFile(Mapping, FileStatus)) {
        continue;
      }
      const std::uint64_t MappingEnd = Mapping.FileOffset + Mapping.Length;
      ReadbackRanges.push_back({Mapping.FileOffset, MappingEnd});
      if (!Mapping.Shared && Mapping.PrivateFileState &&
          std::find(StatesToSync.begin(), StatesToSync.end(),
                    Mapping.PrivateFileState) == StatesToSync.end()) {
        StatesToSync.push_back(Mapping.PrivateFileState);
      }
    }
    MergeFileTransferRanges(ReadbackRanges);

    const int PlanResult = WafexPrepareFileByteMutationPlan(
        CurrentMappings, FileStatus, MinimumFileOffset,
        MaximumFileEnd - MinimumFileOffset, false, ByteMutationPlan);
    if (PlanResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(PlanResult));
    }

    bool HasDirtyEOFTail {};
    if (HasMatchingSharedMappings) {
      const int CollectResult =
          AddressSpace->GetSharedFileBacking().CollectFileChunks(
              static_cast<std::uint64_t>(FileStatus.st_dev),
              static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CollectResult));
      }

      // Bytes beyond EOF cannot be flushed. If this write grows the file,
      // the implicit position leaves their overlap with its payload unknown.
      const std::uint64_t EOFPageOffset = OldSize & ~GuestPageMask;
      const std::uint64_t EOFTailOffset = OldSize & GuestPageMask;
      if (EOFTailOffset != 0) {
        for (const auto &Chunk : SharedFileChunks) {
          FEXCore::CPU::WasmGuestSharedFileChunk::DirtyPageSnapshot Snapshot{};
          {
            FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
            HasDirtyEOFTail = Chunk->SnapshotDirtyRange(
                EOFPageOffset, EOFTailOffset, GuestPageSize - EOFTailOffset,
                Snapshot);
          }
          if (HasDirtyEOFTail) {
            break;
          }
        }
      }

      const auto FlushEnd = std::min(OldSize, MaximumFileEnd);
      const auto FlushLength = FlushEnd > MinimumFileOffset ? FlushEnd - MinimumFileOffset : 0;
      const std::uint64_t FlushResult =
          FEX::HLE::WafexWriteBackSharedFileRange(
              CurrentMappings, static_cast<std::uint64_t>(FileStatus.st_dev),
              static_cast<std::uint64_t>(FileStatus.st_ino), MinimumFileOffset,
              FlushLength, false);
      if (FlushResult != 0) {
        const int SignedFlushResult =
            static_cast<int>(static_cast<std::int64_t>(FlushResult));
        return ErrorResult(ErrorFromNegativeResult(SignedFlushResult));
      }
    }

    errno = 0;
    const ssize_t HostResult = Operation(StableFD, Opaque);
    if (HostResult < 0) {
      return HostErrorResult();
    }
    if (static_cast<std::uint64_t>(HostResult) > Length) {
      return ErrorResult(EIO);
    }
    if (HostResult == 0) {
      return 0;
    }

    struct stat ResultStatus {};
    errno = 0;
    if (::fstat(StableFD, &ResultStatus) != 0 || ResultStatus.st_size < 0) {
      ERROR_AND_DIE_FMT("Wasm unpositioned write committed bytes but file size "
                        "readback failed: errno=%d",
                        errno);
    }
    const std::uint64_t ActualSize =
        static_cast<std::uint64_t>(ResultStatus.st_size);

    // Refresh the valid prefix even with a dirty EOF tail. When the write
    // grew the file, leave that tail unresolved and its private size metadata
    // at the prior observation until the newly exposed bytes can be reconciled.
    const auto ReadbackSize = HasDirtyEOFTail ? std::min(OldSize, ActualSize) : ActualSize;
    ReadBackMappedFileBytes(AddressSpace, ReadbackSource->GetFileDescriptor(), ReadbackRanges, ReadbackSize, SharedFileChunks,
                            ByteMutationPlan, "unpositioned write");

    if (ActualSize >= OldSize && ReadbackSize == ActualSize) {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      for (const auto &State : StatesToSync) {
        State->SetObservedFileSize(ActualSize);
      }
    }

    return static_cast<std::uint64_t>(HostResult);
  }();
  if (HostResultBits == 0 || HasSyscallError(HostResultBits)) {
    return HostResultBits;
  }

  // The destination offset is unknown, so invalidate every executable mapping
  // of this inode after the transaction rather than guessing the written span.
  const int SavedErrno = errno;
  InvalidateMappedFileRefresh(Handler, Frame->Thread, GrowthRefresh);
  for (const auto &Range : ByteMutationPlan.CodeInvalidations) {
    if (Range.Length != 0) {
      Handler->InvalidateCodeRangeIfNecessary(Frame->Thread, Range.GuestBase,
                                              Range.Length, false);
    }
  }
  errno = SavedErrno;
  return HostResultBits;
}

std::uint64_t WafexUnpositionedWriteStableFile(
    FEXCore::Core::CpuStateFrame *Frame, SyscallHandler *Handler, int StableFD,
    std::uint64_t Length, GuestFilePositionedWriteOperation Operation,
    void *Opaque) {
  return UnpositionedWriteStableFile(Frame, Handler, StableFD, Length, Operation, Opaque);
}

static int WriteBackFileTransferSource(
  const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, int FD, bool BorrowedManagedSource,
  const struct stat& Status, std::uint64_t Begin, std::uint64_t Length) noexcept {
  if (BorrowedManagedSource) {
    const auto* Session = WasmAuxiliaryFileMappingScope::Current();
    if (!Session || !Session->ManagedFileIdentity ||
        *Session->ManagedFileIdentity != std::pair {static_cast<std::uint64_t>(Status.st_dev),
                                                   static_cast<std::uint64_t>(Status.st_ino)} ||
        !WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD)) {
      return ESTALE;
    }
    if (Length != 0) {
      // The broker also owns leased pages without an alias in this process.
      const int Result = Session->Client->FlushFile(FD);
      if (Result != 0) {
        return ErrorFromNegativeResult(Result);
      }
    }
  }
  const auto Result = WafexWriteBackSharedFileRange(Mappings, static_cast<std::uint64_t>(Status.st_dev),
    static_cast<std::uint64_t>(Status.st_ino), Begin, Length, false);
  return Result != 0 ? ErrorFromNegativeResult(static_cast<int>(static_cast<std::int64_t>(Result))) : 0;
}

static bool IsRegularSendfileEndpoint(int FD, bool IsOutput) noexcept;
static bool MatchesManagedWritableFileSnapshot(int FD, const struct stat& Status) noexcept;
static int ValidateManagedFileWriteReadback(
    const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
    const struct stat& FileStatus) noexcept;

template<typename Transfer>
static long TransferToImplicitFilePosition(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int SourceFD,
                                           int DestinationFD, bool DestinationIsPinned, bool BorrowedManagedSource,
                                           bool BorrowedManagedDestination,
                                           const std::int64_t* InputOffset,
                                           std::uint64_t Length, const Transfer& CallHost) noexcept {
  struct TransferContext {
    const Transfer& Operation;
    int SourceFD;
    int DestinationFD;
    bool BorrowedManagedSource;
    bool BorrowedManagedDestination;
    const std::int64_t* InputOffset;
    std::uint64_t Length;
  } Context {CallHost, SourceFD, DestinationFD, BorrowedManagedSource, BorrowedManagedDestination, InputOffset, Length};
  using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
  const auto PrepareSource = [](const std::vector<Mapping>& CurrentMappings, void* Opaque) noexcept -> int {
    const auto& Context = *static_cast<const TransferContext*>(Opaque);
    if (Context.BorrowedManagedDestination) {
      struct stat DestinationStatus {};
      errno = 0;
      if (::fstat(Context.DestinationFD, &DestinationStatus) != 0) {
        return errno != 0 ? errno : EIO;
      }
      if (!S_ISREG(DestinationStatus.st_mode) || DestinationStatus.st_size < 0 ||
          !MatchesManagedWritableFileSnapshot(Context.DestinationFD, DestinationStatus)) {
        return ESTALE;
      }
      const int ReadbackError = ValidateManagedFileWriteReadback(CurrentMappings, DestinationStatus);
      if (ReadbackError != 0) {
        return ReadbackError;
      }
    }

    struct stat SourceStatus {};
    errno = 0;
    if (::fstat(Context.SourceFD, &SourceStatus) != 0) {
      return errno != 0 ? errno : EIO;
    }
    const std::uint64_t InputSize = static_cast<std::uint64_t>(SourceStatus.st_size);
    const std::uint64_t InputBegin = Context.InputOffset != nullptr ? static_cast<std::uint64_t>(*Context.InputOffset) : 0;
    const std::uint64_t InputLength = Context.InputOffset == nullptr
      ? InputSize
      : (InputBegin >= InputSize ? 0 : std::min(Context.Length, InputSize - InputBegin));
    return WriteBackFileTransferSource(CurrentMappings, Context.SourceFD, Context.BorrowedManagedSource, SourceStatus,
                                       InputBegin, InputLength);
  };

  if (!DestinationIsPinned) {
    // Preserve source-only writeback under descriptor pressure. The original
    // destination number can be reused, so release the lock before using it.
    {
      auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
      std::vector<Mapping> CurrentMappings;
      const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(CurrentMappings);
      if (CaptureResult != 0) {
        errno = ErrorFromNegativeResult(CaptureResult);
        return -1;
      }
      const int PrepareError = PrepareSource(CurrentMappings, &Context);
      if (PrepareError != 0) {
        errno = PrepareError;
        return -1;
      }
    }
    return CallHost(SourceFD, DestinationFD);
  }

  // One VMA critical section covers source writeback, destination staging,
  // the data transfer and readback. Both pins retain their original OFD.
  const auto InvokeTransfer = [](int StableFD, void* Opaque) noexcept -> ssize_t {
    const auto& Context = *static_cast<const TransferContext*>(Opaque);
    return Context.Operation(Context.SourceFD, StableFD);
  };
  const long Result = static_cast<long>(UnpositionedWriteStableFile(Frame, Handler, DestinationFD, Length, InvokeTransfer,
                                                                    &Context, PrepareSource));
  if (Result < 0) {
    errno = static_cast<int>(-Result);
    return -1;
  }
  return Result;
}

static long RawSendfile64(int SourceFD, int DestinationFD, std::int64_t* InputOffset, std::uint64_t Count) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_sendfile64, DestinationFD, SourceFD,
                             static_cast<long>(reinterpret_cast<std::uintptr_t>(InputOffset)), static_cast<long>(Count));
}

static bool IsRegularSendfileEndpoint(int FD, bool IsOutput) noexcept {
  struct stat Status {};
  errno = 0;
  if (::fstat(FD, &Status) != 0 || !S_ISREG(Status.st_mode) || Status.st_size < 0) {
    return false;
  }
  errno = 0;
  const int Flags = ::fcntl(FD, F_GETFL);
  return Flags >= 0 && (Flags & O_ACCMODE) != (IsOutput ? O_RDONLY : O_WRONLY) &&
         (!IsOutput || (Flags & O_APPEND) == 0)
#ifdef O_PATH
         && (Flags & O_PATH) == 0
#endif
#ifdef O_DIRECT
         && (Flags & O_DIRECT) == 0
#endif
    ;
}

static bool MatchesManagedWritableFileSnapshot(int FD, const struct stat& Status) noexcept {
  const auto* Session = WasmAuxiliaryFileMappingScope::Current();
  return Session != nullptr && Session->Writable && Session->ManagedFileIdentity &&
         Session->ManagedFileIdentity->first == static_cast<std::uint64_t>(Status.st_dev) &&
         Session->ManagedFileIdentity->second == static_cast<std::uint64_t>(Status.st_ino) &&
         WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD);
}

static bool IsManagedCopyFileRangeDestination(int FD, const struct stat& Status) noexcept {
  if (!MatchesManagedWritableFileSnapshot(FD, Status)) {
    return false;
  }
  errno = 0;
  const int Flags = ::fcntl(FD, F_GETFL);
  return Flags >= 0 && (Flags & O_ACCMODE) != O_RDONLY && (Flags & O_APPEND) == 0
#ifdef O_PATH
         && (Flags & O_PATH) == 0
#endif
#ifdef O_DIRECT
         && (Flags & O_DIRECT) == 0
#endif
    ;
}

static bool IsSameFilesystemRegularCopySource(int FD, const struct stat& DestinationStatus) noexcept {
  struct stat SourceStatus {};
  errno = 0;
  if (::fstat(FD, &SourceStatus) != 0 || !S_ISREG(SourceStatus.st_mode) || SourceStatus.st_size < 0 ||
      SourceStatus.st_dev != DestinationStatus.st_dev) {
    return false;
  }
  errno = 0;
  const int Flags = ::fcntl(FD, F_GETFL);
  return Flags >= 0 && (Flags & O_ACCMODE) != O_WRONLY
#ifdef O_PATH
         && (Flags & O_PATH) == 0
#endif
#ifdef O_DIRECT
         && (Flags & O_DIRECT) == 0
#endif
    ;
}

template<typename Operation>
static ssize_t RunManagedFileWriteTransaction(
    const std::shared_ptr<FEXCore::CPU::WasmSharedFileLeaseClient>& Client, int FD, Operation&& CallHost) noexcept {
  if (!Client) {
    errno = ESTALE;
    return -1;
  }
  const int BeginResult = Client->BeginFileWrite(FD);
  if (BeginResult != 0) {
    errno = ErrorFromNegativeResult(BeginResult);
    return -1;
  }

  errno = 0;
  const ssize_t Result = CallHost();
  const int HostError = errno;
  const int EndResult = Client->EndFileWrite();
  if (EndResult != 0) {
    ERROR_AND_DIE_FMT("Wasm managed file write transaction could not be ended after Begin: result={}", EndResult);
  }
  errno = HostError;
  return Result;
}

static int ValidateManagedFileWriteReadback(
    const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
    const struct stat& FileStatus) noexcept {
  const bool HasBusErrorMapping = std::any_of(Mappings.begin(), Mappings.end(), [&](const auto& Mapping) {
    return Mapping.BusError && IsSameRegularFile(Mapping, FileStatus);
  });
  if (!HasBusErrorMapping) {
    return 0;
  }

  const bool HasReadableFileSource = std::any_of(Mappings.begin(), Mappings.end(), [&](const auto& Mapping) {
    return IsSameRegularFile(Mapping, FileStatus) && Mapping.FileSource &&
           IsRegularSendfileEndpoint(Mapping.FileSource->GetFileDescriptor(), false);
  });
  return HasReadableFileSource ? 0 : EOPNOTSUPP;
}

static bool IsManagedWritableAuxiliaryFileMapping(
    const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping,
    const struct stat& FileStatus) noexcept {
  return IsSameRegularFile(Mapping, FileStatus) && Mapping.Shared && !Mapping.BusError &&
         Mapping.AuxiliaryReadBacking && Mapping.AuxiliaryReadBacking->IsWritable() && !Mapping.BackingOwner &&
         !Mapping.PrivateFileState && !Mapping.SharedFileChunk && !Mapping.SharedAnonymousSource && !Mapping.GrowDown &&
         !Mapping.WipeOnFork && Mapping.BackingBase.has_value();
}

static void RefreshMappedFileLocked(FEXCore::Core::CpuStateFrame* Frame, int DestinationFD, std::uint64_t Begin,
                                    std::uint64_t End, std::uint64_t PreviousSize,
                                    std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings,
                                    MappedFileRefresh& Refresh, const char* Operation,
                                    bool SkipManagedAuxiliaryReadback) {
  auto* AddressSpace = Frame->WasmAddressSpace;
  std::vector<CowPageRange> CowRangesToClear;
  std::vector<FileTransferRange> ReadbackRanges;
  struct stat FileStatus {};
  if (::fstat(DestinationFD, &FileStatus) != 0 || FileStatus.st_size < 0) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination metadata readback failed: errno={}", Operation, errno);
  }
  const auto FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
  End = std::min(End, FileSize);
  std::uint64_t RoundedFileSize {};
  if (!RoundGuestFileSize(FileSize, RoundedFileSize)) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but the destination size cannot be page-aligned", Operation);
  }

  const FEXCore::CPU::WasmGuestFileSource* ReadbackSource {};
  bool HasSharedMappings {};
  try {
    ReadbackRanges.reserve(Mappings.size());
    for (const auto& Mapping : Mappings) {
      if (!IsSameRegularFile(Mapping, FileStatus) ||
          (SkipManagedAuxiliaryReadback && IsManagedWritableAuxiliaryFileMapping(Mapping, FileStatus)) ||
          Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
        continue;
      }
      const auto MappingEnd = Mapping.FileOffset + Mapping.Length;
      if (Mapping.BusError) {
        // Use this VMA's present fault boundary. Other aliases may have
        // observed different file sizes while the pipe operation slept.
        const auto OverlayEnd = std::min(MappingEnd, RoundedFileSize);
        if (Mapping.FileOffset >= OverlayEnd) {
          continue;
        }
        const int Result = PrepareFileGrowthOverlay(Mapping, Mapping.FileOffset, OverlayEnd,
          AddressSpace->GetSharedFileBacking(), Refresh.Overlays, CowRangesToClear);
        if (Result != 0) {
          ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination backing failed: errno={}", Operation, -Result);
        }
        if (Mapping.Shared) {
          // The new backing needs the whole visible file range, including
          // any sparse gap between the former EOF and the payload.
          ReadbackRanges.push_back({Mapping.FileOffset, std::min(OverlayEnd, FileSize)});
          HasSharedMappings = true;
        }
      } else {
        auto ObservedSize = PreviousSize;
        if (Mapping.PrivateFileState) {
          FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
          ObservedSize = Mapping.PrivateFileState->ObservedFileSize();
        }
        const bool ExposedTail = ObservedSize < FileSize;
        const auto ReadBegin = ExposedTail ? std::min(Begin, ObservedSize) : Begin;
        const auto ReadEnd = ExposedTail ? FileSize : End;
        const auto OverlapBegin = std::max(ReadBegin, Mapping.FileOffset);
        const auto OverlapEnd = std::min(ReadEnd, MappingEnd);
        if (OverlapBegin >= OverlapEnd) {
          continue;
        }
        ReadbackRanges.push_back({OverlapBegin, OverlapEnd});
        HasSharedMappings |= Mapping.Shared;
      }
      if (!ReadbackSource && IsRegularSendfileEndpoint(Mapping.FileSource->GetFileDescriptor(), false)) {
        ReadbackSource = Mapping.FileSource.get();
      }
    }
  } catch (const std::bad_alloc&) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination range allocation failed", Operation);
  } catch (const std::length_error&) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination range count overflowed", Operation);
  }
  if (SkipManagedAuxiliaryReadback && Begin < End) {
    const int InvalidationResult = CollectSharedFileCodeInvalidationRanges(
      Mappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), Begin,
      End - Begin, Refresh.ManagedFileCodeInvalidations);
    if (InvalidationResult != 0) {
      ERROR_AND_DIE_FMT("Wasm {} committed bytes but executable alias invalidation could not be prepared: errno={}",
                        Operation, -InvalidationResult);
    }
    Refresh.ManagedFileCoveredLength = End - Begin;
  }
  if (Refresh.Overlays.empty() && ReadbackRanges.empty()) {
    return;
  }
  if (!ReadbackSource) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but mapped-file readback has no readable descriptor", Operation);
  }
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  if (!Refresh.Overlays.empty()) {
    const int PrepareResult = AddressSpace->PrepareCurrentOverlays(Refresh.Overlays, false, Prepared);
    if (PrepareResult != 0) {
      ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination mapping preparation failed: errno={}", Operation, -PrepareResult);
    }
  }
  if (!ReadbackRanges.empty()) {
    MergeFileTransferRanges(ReadbackRanges);
    const auto RangeBegin = ReadbackRanges.front().Begin;
    Refresh.CoveredLength = ReadbackRanges.back().End - RangeBegin;
    const int PlanResult = WafexPrepareFileByteMutationPlan(Mappings, FileStatus, RangeBegin, Refresh.CoveredLength, true, Refresh.Plan);
    if (PlanResult != 0) {
      ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination alias preparation failed: errno={}", Operation, -PlanResult);
    }
  }
  if (HasSharedMappings) {
    const int CollectResult = AddressSpace->GetSharedFileBacking().CollectFileChunks(
      static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), Refresh.Chunks);
    if (CollectResult != 0) {
      ERROR_AND_DIE_FMT("Wasm {} committed bytes but destination cache collection failed: errno={}", Operation, -CollectResult);
    }
  }
  const int ReadbackFD = ReadbackSource->GetFileDescriptor();
  for (const auto& Overlay : Refresh.Overlays) {
    if (!Overlay.Shared) {
      // The newly allocated private backing is not yet visible to guest
      // loads. Populate it regardless of the old image's COW bitmap.
      auto* Bytes = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(*Overlay.BackingBase));
      const auto Amount = static_cast<std::size_t>(std::min(Overlay.Length, FileSize - Overlay.FileOffset));
      ReadBackFileBytes(ReadbackFD, Overlay.FileOffset, {Bytes, Amount}, Operation);
    }
  }
  ReadBackMappedFileBytes(AddressSpace, ReadbackFD, ReadbackRanges, FileSize, Refresh.Chunks, Refresh.Plan, Operation);

  if (!Refresh.Overlays.empty()) {
    // A raw truncate outside this process's VMA serialization could race
    // the readback. Never publish pages known to have lost their backing.
    struct stat LatestStatus {};
    if (::fstat(DestinationFD, &LatestStatus) != 0 || LatestStatus.st_size < FileStatus.st_size) {
      ERROR_AND_DIE_FMT("Wasm {} destination shrank while restoring mapped backing", Operation);
    }
  }
  FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
  for (const auto& Range : CowRangesToClear) {
    Range.PrivateFileState->ClearCowRange(Range.ImageOffset, Range.Length);
  }
  for (const auto& Mapping : Mappings) {
    if (Mapping.PrivateFileState && IsSameRegularFile(Mapping, FileStatus) &&
        Mapping.PrivateFileState->ObservedFileSize() < FileSize) {
      Mapping.PrivateFileState->SetObservedFileSize(FileSize);
    }
  }
  if (!Refresh.Overlays.empty() &&
      AddressSpace->PublishMappingsLocked(std::move(Prepared), Refresh.RetiredSnapshot, MemoryGuard) != 0) {
    ERROR_AND_DIE_FMT("Wasm {} committed bytes but lost its prepared address-space owner", Operation);
  }
}

static void RefreshSpliceDestination(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int DestinationFD,
                                     std::uint64_t Begin, std::uint64_t End, std::uint64_t PreSpliceSize,
                                     bool SkipManagedAuxiliaryReadback) {
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  MappedFileRefresh Refresh;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    // The pipe may have blocked across a mapping replacement.
    const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
    if (CaptureResult != 0) {
      ERROR_AND_DIE_FMT("Wasm splice committed bytes but destination mappings could not be captured: errno={}", -CaptureResult);
    }
    RefreshMappedFileLocked(Frame, DestinationFD, Begin, End, PreSpliceSize, Mappings, Refresh, "splice",
                            SkipManagedAuxiliaryReadback);
  }
  InvalidateMappedFileRefresh(Handler, Frame->Thread, Refresh);
}

std::uint64_t WafexShiftFileRangeStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                          std::uint64_t Offset, std::uint64_t Length, bool Collapse,
                                          bool BorrowedManagedFD, GuestFileMutationOperation Operation, void* Opaque) {
  constexpr std::uint64_t MaxFileSize = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Handler == nullptr || Frame->Thread == nullptr || StableFD < 0 || Operation == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (Length == 0 || Offset > MaxFileSize || Length > MaxFileSize - Offset) {
    return Operation(StableFD, Opaque);
  }
  if (Frame->WasmAddressSpace == nullptr) {
    return Operation(StableFD, Opaque);
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  const auto RunHostOperation = [&](const struct stat& ExpectedStatus, std::optional<std::uint64_t> ShrinkSize) noexcept -> std::uint64_t {
    if (!BorrowedManagedFD) {
      return Operation(StableFD, Opaque);
    }
    const auto* Session = WasmAuxiliaryFileMappingScope::Current();
    if (Session == nullptr || !Session->Writable || !Session->Client ||
        !MatchesManagedWritableFileSnapshot(StableFD, ExpectedStatus)) {
      return ErrorResult(ESTALE);
    }
    if (Collapse && !ShrinkSize) {
      return ErrorResult(EOPNOTSUPP);
    }
    const int BeginResult = ShrinkSize ? Session->Client->BeginFileShrink(StableFD, *ShrinkSize)
                                       : Session->Client->BeginFileWrite(StableFD);
    if (BeginResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(BeginResult));
    }
    struct stat CurrentStatus {};
    if (::fstat(StableFD, &CurrentStatus) != 0 || CurrentStatus.st_size != ExpectedStatus.st_size ||
        !MatchesManagedWritableFileSnapshot(StableFD, CurrentStatus)) {
      const int EndResult = Session->Client->EndFileWrite();
      if (EndResult != 0) {
        ERROR_AND_DIE_FMT("Wasm managed file range shift could not end its broker transaction: result={}", EndResult);
      }
      return ErrorResult(ESTALE);
    }
    const std::uint64_t HostResult = Operation(StableFD, Opaque);
    const int EndResult = Session->Client->EndFileWrite();
    if (EndResult != 0) {
      ERROR_AND_DIE_FMT("Wasm managed file range shift could not end its broker transaction: result={}", EndResult);
    }
    return HostResult;
  };

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> MutationMappings;
  std::vector<GuestInvalidationRange> MappingInvalidations;
  std::vector<PartialPageTail> PartialPageTails;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedFileChunks;
  std::vector<CowPageRange> CowRangesToClear;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>> StatesToSync;
  std::vector<FileTransferRange> ReadbackRanges;
  GuestFileByteMutationPlan ByteMutationPlan;
  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> ReadbackSource;
  std::shared_ptr<const void> RetiredSnapshot;
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  PreparedGrowthCacheRollback GrowthCacheRollback;
  std::uint64_t OldSize {};
  std::uint64_t NewSize {};
  std::uint64_t RoundedOldSize {};
  std::uint64_t RoundedNewSize {};
  std::uint64_t InvalidationBegin {};
  std::uint64_t MutationEnd {};
  bool HasMatchingSharedMappings {};
  bool HasPreparedOverlays {};
  std::uint64_t Result {};

  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    struct stat FileStatus {};
    errno = 0;
    if (::fstat(StableFD, &FileStatus) != 0) {
      return HostErrorResult();
    }
    if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      return Operation(StableFD, Opaque);
    }
    if (BorrowedManagedFD && !MatchesManagedWritableFileSnapshot(StableFD, FileStatus)) {
      return ErrorResult(ESTALE);
    }
    OldSize = static_cast<std::uint64_t>(FileStatus.st_size);

    const bool InvalidRange = Collapse ? (Offset > OldSize || Length >= OldSize - Offset)
                                       : (Offset >= OldSize || Length > MaxFileSize - OldSize);
    if (InvalidRange) {
      // These range conditions are rejected by Linux before filesystem
      // mutation. Preserve the host's error selection and ordering.
      return Operation(StableFD, Opaque);
    }

    struct statfs FilesystemStatus {};
    errno = 0;
    if (::fstatfs(StableFD, &FilesystemStatus) != 0) {
      return HostErrorResult();
    }
    const bool IsExt4 = static_cast<unsigned long>(FilesystemStatus.f_type) ==
                        static_cast<unsigned long>(EXT4_SUPER_MAGIC);
    if (!IsExt4) {
      const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
      if (CaptureResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CaptureResult));
      }
      const bool HasMatchingMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Mapping) {
        return IsSameRegularFile(Mapping, FileStatus);
      });
      if (HasMatchingMappings) {
        return ErrorResult(EOPNOTSUPP);
      }
      return RunHostOperation(FileStatus, std::nullopt);
    }

    const auto FilesystemBlockSize = static_cast<std::uint64_t>(FilesystemStatus.f_bsize);
    if (FilesystemBlockSize == 0 || Offset % FilesystemBlockSize != 0 || Length % FilesystemBlockSize != 0) {
      // Let ext4 preserve its native argument validation and errno ordering.
      return Operation(StableFD, Opaque);
    }

    NewSize = Collapse ? OldSize - Length : OldSize + Length;
    const auto ShrinkSize = Collapse ? std::optional {NewSize} : std::nullopt;
    InvalidationBegin = Offset & ~GuestPageMask;
    MutationEnd = Collapse ? OldSize : NewSize;
    if (!RoundGuestFileSize(OldSize, RoundedOldSize) || !RoundGuestFileSize(NewSize, RoundedNewSize)) {
      return ErrorResult(EOVERFLOW);
    }

    try {
      const int CaptureResult = AddressSpace->CaptureMappings(CurrentMappings);
      if (CaptureResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CaptureResult));
      }
      if (CurrentMappings.size() > std::numeric_limits<std::size_t>::max() / 2) {
        return ErrorResult(ENOMEM);
      }
      Overlays.reserve(CurrentMappings.size());
      MappingInvalidations.reserve(CurrentMappings.size() * 2);
      PartialPageTails.reserve(CurrentMappings.size());
      CowRangesToClear.reserve(CurrentMappings.size() * 2);
      StatesToSync.reserve(CurrentMappings.size());
      MutationMappings.reserve(CurrentMappings.size() * 2);
      ReadbackRanges.reserve(CurrentMappings.size() * 2);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    const bool HasMatchingFileMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Mapping) {
      return IsSameRegularFile(Mapping, FileStatus);
    });
    if (BorrowedManagedFD && !Collapse) {
      const bool HasBusErrorMapping = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Mapping) {
        return Mapping.BusError && IsSameRegularFile(Mapping, FileStatus);
      });
      if (HasBusErrorMapping) {
        // Insert can grow the file, but the broker API cannot grant new page
        // leases needed to replace existing bus-error tail mappings.
        return ErrorResult(EOPNOTSUPP);
      }
    }

    if (!HasMatchingFileMappings) {
      return RunHostOperation(FileStatus, ShrinkSize);
    }

    const std::uint64_t FlushLength = OldSize > InvalidationBegin ? OldSize - InvalidationBegin : 0;
    if (FlushLength != 0) {
      const auto FlushResult = WafexWriteBackSharedFileRange(
        CurrentMappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino),
        InvalidationBegin, FlushLength, false);
      if (FlushResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(static_cast<int>(static_cast<std::int64_t>(FlushResult))));
      }
    }

    const bool ZeroNewlyExposedBytes = true;
    try {
      if (NewSize > OldSize) {
        GrowthCacheRollback.Arm(AddressSpace->GetSharedFileBacking(), static_cast<std::uint64_t>(FileStatus.st_dev),
                                static_cast<std::uint64_t>(FileStatus.st_ino), RoundedOldSize, RoundedNewSize);
      }
      const int PrepareResult = PrepareFileSizeMappings(FileStatus, NewSize, CurrentMappings, Overlays, MappingInvalidations,
                                                        PartialPageTails, AddressSpace->GetSharedFileBacking(), CowRangesToClear,
                                                        StatesToSync, ZeroNewlyExposedBytes, Collapse && BorrowedManagedFD);
      if (PrepareResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(PrepareResult));
      }
      MutationMappings.insert(MutationMappings.end(), CurrentMappings.begin(), CurrentMappings.end());
      MutationMappings.insert(MutationMappings.end(), Overlays.begin(), Overlays.end());
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    HasPreparedOverlays = !Overlays.empty();
    if (HasPreparedOverlays) {
      const int PrepareResult = NewSize > OldSize
                                  ? AddressSpace->PrepareCurrentFileGrowthOverlays(
                                      Overlays, static_cast<std::uint64_t>(FileStatus.st_dev),
                                      static_cast<std::uint64_t>(FileStatus.st_ino), RoundedOldSize, RoundedNewSize, Prepared)
                                  : AddressSpace->PrepareCurrentOverlays(Overlays, false, Prepared);
      if (PrepareResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(PrepareResult));
      }
    }

    const int PlanResult = WafexPrepareFileByteMutationPlan(
      MutationMappings, FileStatus, InvalidationBegin, MutationEnd - InvalidationBegin, false, ByteMutationPlan);
    if (PlanResult != 0) {
      return ErrorResult(ErrorFromNegativeResult(PlanResult));
    }

    for (const auto& Mapping : MutationMappings) {
      if (!IsSameRegularFile(Mapping, FileStatus) || Mapping.BusError ||
          (BorrowedManagedFD && IsManagedWritableAuxiliaryFileMapping(Mapping, FileStatus))) {
        continue;
      }
      if (Mapping.Length == 0 || Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
        return ErrorResult(EOPNOTSUPP);
      }
      const std::uint64_t MappingEnd = Mapping.FileOffset + Mapping.Length;
      const std::uint64_t ReadBegin = std::max(InvalidationBegin, Mapping.FileOffset);
      const std::uint64_t ReadEnd = std::min(NewSize, MappingEnd);
      if (ReadBegin < ReadEnd) {
        ReadbackRanges.push_back({ReadBegin, ReadEnd});
      }
    }
    MergeFileTransferRanges(ReadbackRanges);

    if (!ReadbackRanges.empty()) {
      for (const auto& Mapping : MutationMappings) {
        if (IsSameRegularFile(Mapping, FileStatus) && Mapping.FileSource &&
            IsRegularSendfileEndpoint(Mapping.FileSource->GetFileDescriptor(), false)) {
          ReadbackSource = Mapping.FileSource;
          break;
        }
      }
      if (!ReadbackSource) {
        return ErrorResult(EOPNOTSUPP);
      }
    }

    HasMatchingSharedMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Mapping) {
      return Mapping.Shared && IsSameRegularFile(Mapping, FileStatus);
    });
    if (HasMatchingSharedMappings) {
      const int CollectResult = AddressSpace->GetSharedFileBacking().CollectFileChunks(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        return ErrorResult(ErrorFromNegativeResult(CollectResult));
      }
    }

    Result = RunHostOperation(FileStatus, ShrinkSize);
    if (static_cast<std::int64_t>(Result) < 0) {
      return Result;
    }

    struct stat LatestStatus {};
    errno = 0;
    if (::fstat(StableFD, &LatestStatus) != 0 || LatestStatus.st_size < 0 ||
        static_cast<std::uint64_t>(LatestStatus.st_size) != NewSize) {
      ERROR_AND_DIE_FMT("Wasm fallocate range shift committed but file size did not match its prepared result");
    }

    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      // ext4 invalidates private COW pages from the page containing Offset
      // through the surviving file image. Clear those bits before repopulating
      // the backing so both ordinary and prepared private overlays get the
      // shifted file bytes.
      for (const CowPageRange& Range : CowRangesToClear) {
        Range.PrivateFileState->ClearCowRange(Range.ImageOffset, Range.Length);
      }
      for (const auto& Mapping : MutationMappings) {
        if (Mapping.Shared || Mapping.BusError || !Mapping.PrivateFileState || !IsSameRegularFile(Mapping, FileStatus)) {
          continue;
        }
        const std::uint64_t MappingEnd = Mapping.FileOffset + Mapping.Length;
        const std::uint64_t ClearBegin = std::max(InvalidationBegin, Mapping.FileOffset);
        const std::uint64_t ClearEnd = std::min(NewSize, MappingEnd);
        if (ClearBegin < ClearEnd) {
          Mapping.PrivateFileState->ClearCowRange(Mapping.PrivateFileImageOffset + (ClearBegin - Mapping.FileOffset),
                                                  ClearEnd - ClearBegin);
        }
      }
      for (const PartialPageTail& Tail : PartialPageTails) {
        if (!Tail.PrivateFileState->IsCowPage(Tail.PrivateFileImageOffset)) {
          std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Tail.HostAddress)), 0,
                      static_cast<std::size_t>(Tail.Length));
        }
      }
      if (HasMatchingSharedMappings) {
        AddressSpace->GetSharedFileBacking().CommitFileSizeChange(SharedFileChunks, OldSize, NewSize, RoundedNewSize,
                                                                  ZeroNewlyExposedBytes);
      }
    }

    if (!ReadbackRanges.empty()) {
      ReadBackMappedFileBytes(AddressSpace, ReadbackSource->GetFileDescriptor(), ReadbackRanges, NewSize, SharedFileChunks,
                              ByteMutationPlan, "fallocate range shift");
    }

    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      for (const auto& State : StatesToSync) {
        State->SetObservedFileSize(NewSize);
      }
      if (HasPreparedOverlays &&
          AddressSpace->PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, MemoryGuard) != 0) {
        ERROR_AND_DIE_FMT("Wasm fallocate range shift lost its prepared address-space owner");
      }
      if (NewSize > OldSize) {
        GrowthCacheRollback.ResetSuffix(RoundedNewSize, MemoryGuard);
      }
    }

  }

  const auto CodeLength = MutationEnd - InvalidationBegin;
  if (CodeLength != 0) {
    InvalidateSharedFileCodeRanges(Handler, Frame->Thread, ByteMutationPlan.CodeInvalidations, CodeLength);
  }
  for (const auto& Range : MappingInvalidations) {
    Handler->InvalidateCodeRangeIfNecessary(Frame->Thread, Range.Base, Range.Length, false);
  }

  return Result;
}

std::optional<long> WafexSplicePipeToFileStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int InFD,
                                                int OutFD, std::int64_t* OutputOffset, std::uint64_t Length,
                                                std::uint32_t Flags) noexcept {
  constexpr std::uint32_t SupportedFlags = SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE | SPLICE_F_GIFT;
  if (Handler == nullptr || Frame->Thread == nullptr || !IsSoftwareAddressSpaceEnabled(Frame) ||
      (OutputOffset && *OutputOffset < 0) || (Flags & ~SupportedFlags) != 0 ||
      !IsRegularSendfileEndpoint(OutFD, true)) {
    return std::nullopt;
  }
  struct stat CandidateOutputStatus {};
  if (::fstat(OutFD, &CandidateOutputStatus) != 0 || !S_ISREG(CandidateOutputStatus.st_mode) ||
      CandidateOutputStatus.st_size < 0) {
    return std::nullopt;
  }
  const bool BorrowedManagedDestination = MatchesManagedWritableFileSnapshot(OutFD, CandidateOutputStatus);

  errno = 0;
  const ScopedFileDescriptor Source {::fcntl(InFD, F_DUPFD_CLOEXEC, 0)};
  if (Source.Get() < 0) {
    const int PinError = errno;
    if (BorrowedManagedDestination) {
      struct stat InputCandidateStatus {};
      const int InputCandidateFlags = ::fcntl(InFD, F_GETFL);
      if (::fstat(InFD, &InputCandidateStatus) == 0 && S_ISFIFO(InputCandidateStatus.st_mode) &&
          InputCandidateFlags >= 0 && (InputCandidateFlags & O_ACCMODE) != O_WRONLY
#ifdef O_PATH
          && (InputCandidateFlags & O_PATH) == 0
#endif
      ) {
        errno = FEX::HLE::NormalizeHostErrno(PinError);
        return -1;
      }
    }
    return std::nullopt;
  }
  if (Source.Get() == OutFD) {
    if (BorrowedManagedDestination) {
      errno = ESTALE;
      return -1;
    }
    return std::nullopt;
  }
  struct stat InputStatus {};
  const int InputFlags = ::fcntl(Source.Get(), F_GETFL);
  if (InputFlags < 0 || (InputFlags & O_ACCMODE) == O_WRONLY ||
#ifdef O_PATH
      (InputFlags & O_PATH) != 0 ||
#endif
      ::fstat(Source.Get(), &InputStatus) != 0 || !S_ISFIFO(InputStatus.st_mode)) {
    return std::nullopt;
  }
  const int DestinationNumber = BorrowedManagedDestination ? OutFD : ::fcntl(OutFD, F_DUPFD_CLOEXEC, 0);
  const ScopedFileDescriptor Destination {DestinationNumber, !BorrowedManagedDestination};
  if (Destination.Get() < 0) {
    return std::nullopt;
  }
  if (!IsRegularSendfileEndpoint(Destination.Get(), true)) {
    if (BorrowedManagedDestination) {
      errno = ESTALE;
      return -1;
    }
    return std::nullopt;
  }

  const auto Begin = OutputOffset ? static_cast<std::uint64_t>(*OutputOffset) : 0;
  std::uint64_t PreSpliceSize {};
  struct stat DestinationStatus {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    if (::fstat(Destination.Get(), &DestinationStatus) != 0 || DestinationStatus.st_size < 0 ||
        (BorrowedManagedDestination && !MatchesManagedWritableFileSnapshot(Destination.Get(), CandidateOutputStatus))) {
      if (BorrowedManagedDestination) {
        errno = ESTALE;
        return -1;
      }
      return std::nullopt;
    }
    const auto FileSize = static_cast<std::uint64_t>(DestinationStatus.st_size);
    PreSpliceSize = FileSize;
    const auto FlushLength = OutputOffset ? (Begin < FileSize ? std::min(Length, FileSize - Begin) : 0) : FileSize;
    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
    if (FlushLength != 0 || (BorrowedManagedDestination && Length != 0)) {
      const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
      if (CaptureResult != 0) {
        errno = ErrorFromNegativeResult(CaptureResult);
        return -1;
      }
      if (BorrowedManagedDestination && Length != 0) {
        const int ReadbackError = ValidateManagedFileWriteReadback(Mappings, DestinationStatus);
        if (ReadbackError != 0) {
          errno = ReadbackError;
          return -1;
        }
      }
    }
    if (FlushLength != 0) {
      const auto FlushResult = WafexWriteBackSharedFileRange(Mappings, static_cast<std::uint64_t>(DestinationStatus.st_dev),
        static_cast<std::uint64_t>(DestinationStatus.st_ino), Begin, FlushLength, false);
      if (FlushResult != 0) {
        errno = ErrorFromNegativeResult(static_cast<int>(static_cast<std::int64_t>(FlushResult)));
        return -1;
      }
    }
  }

  // Neither mapping nor memory synchronization may span a pipe operation.
  const auto CallHost = [&]() noexcept -> ssize_t {
    errno = 0;
    return static_cast<ssize_t>(Wafex::HostSyscall(SYS_splice, Source.Get(), 0L, Destination.Get(),
      static_cast<long>(reinterpret_cast<std::uintptr_t>(OutputOffset)), static_cast<long>(Length), static_cast<long>(Flags)));
  };
  long Result {};
  if (BorrowedManagedDestination && Length != 0) {
    const auto* Session = WasmAuxiliaryFileMappingScope::Current();
    if (Session == nullptr || !Session->Writable || !Session->Client ||
        !MatchesManagedWritableFileSnapshot(Destination.Get(), DestinationStatus)) {
      errno = ESTALE;
      return -1;
    }
    // BeginFileWrite keeps peer broker writes serialized while splice may
    // block on its pipe. No VMA or guest-memory lock is held across this call.
    Result = static_cast<long>(RunManagedFileWriteTransaction(Session->Client, Destination.Get(), [&]() noexcept -> ssize_t {
      if (!MatchesManagedWritableFileSnapshot(Destination.Get(), DestinationStatus)) {
        errno = ESTALE;
        return -1;
      }
      return CallHost();
    }));
  } else {
    Result = static_cast<long>(CallHost());
  }
  const int HostError = errno;
  if (Result > 0) {
    // Explicit offsets report the actual positive prefix. For a shared f_pos
    // there is no independent way to discover where this splice wrote.
    const auto End = OutputOffset ? static_cast<std::uint64_t>(*OutputOffset) : std::numeric_limits<std::uint64_t>::max();
    if (OutputOffset && (End < Begin || End - Begin != static_cast<std::uint64_t>(Result))) {
      ERROR_AND_DIE_FMT("Wasm splice committed bytes but returned an inconsistent destination offset");
    }
    RefreshSpliceDestination(Frame, Handler, Destination.Get(), Begin, End, PreSpliceSize,
                             BorrowedManagedDestination && Length != 0);
  }
  errno = HostError;
  return Result;
}

static std::optional<long> TrySendfileToRegularFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler,
                                                     int InFD, int OutFD, std::int64_t* InputOffset,
                                                     std::uint64_t Count) noexcept {
  if (Handler == nullptr || Frame->Thread == nullptr || !IsSoftwareAddressSpaceEnabled(Frame) ||
      !IsRegularSendfileEndpoint(OutFD, true)) {
    return std::nullopt;
  }

  const bool BorrowedManagedSource = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(InFD);
  int StableSourceFD = InFD;
  if (!BorrowedManagedSource) {
    StableSourceFD = ::fcntl(InFD, F_DUPFD_CLOEXEC, 0);
  }
  const ScopedFileDescriptor Source {StableSourceFD, !BorrowedManagedSource};
  if (!BorrowedManagedSource && Source.Get() == OutFD && Source.Get() >= 0) {
    // The original destination closed before the source pin acquired its number.
    return RawSendfile64(Source.Get(), -1, InputOffset, Count);
  }
  if (Source.Get() < 0 || !IsRegularSendfileEndpoint(Source.Get(), false)) {
    return std::nullopt;
  }

  const bool BorrowedManagedDestination = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(OutFD);
  int StableDestinationFD = OutFD;
  if (!BorrowedManagedDestination) {
    StableDestinationFD = ::fcntl(OutFD, F_DUPFD_CLOEXEC, 0);
  }
  const ScopedFileDescriptor Destination {StableDestinationFD, !BorrowedManagedDestination};
  if (Destination.Get() < 0 || !IsRegularSendfileEndpoint(Destination.Get(), true)) {
    return std::nullopt;
  }

  // Preserve the source-only path's basic kernel validation before writeback.
  // The zero-byte check owns a separate offset copy and uses the same two OFDs.
  std::int64_t ProbeOffset = InputOffset != nullptr ? *InputOffset : 0;
  const long ProbeResult = RawSendfile64(Source.Get(), Destination.Get(), InputOffset != nullptr ? &ProbeOffset : nullptr, 0);
  if (ProbeResult < 0) {
    return ProbeResult;
  }
  if (ProbeResult != 0) {
    errno = EIO;
    return -1;
  }
  if (BorrowedManagedSource && WafexBorrowedReadFDIsStale(Source.Get())) {
    errno = ESTALE;
    return -1;
  }

  if (BorrowedManagedDestination) {
    using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
    struct ManagedSendfileContext {
      int SourceFD;
      int DestinationFD;
      bool BorrowedManagedSource;
      std::int64_t* InputOffset;
      std::uint64_t Count;
      struct stat OutputStatus {};
    } Context {Source.Get(), Destination.Get(), BorrowedManagedSource, InputOffset, Count};

    const auto PrepareManagedSendfile = [](const std::vector<Mapping>& CurrentMappings, void* Opaque) noexcept -> int {
      auto& Context = *static_cast<ManagedSendfileContext*>(Opaque);
      struct stat OutputStatus {};
      errno = 0;
      if (::fstat(Context.DestinationFD, &OutputStatus) != 0) {
        return errno != 0 ? errno : EIO;
      }
      if (!S_ISREG(OutputStatus.st_mode) || OutputStatus.st_size < 0 ||
          !MatchesManagedWritableFileSnapshot(Context.DestinationFD, OutputStatus)) {
        return ESTALE;
      }
      Context.OutputStatus = OutputStatus;
      const int ReadbackError = ValidateManagedFileWriteReadback(CurrentMappings, OutputStatus);
      if (ReadbackError != 0) {
        return ReadbackError;
      }

      struct stat InputStatus {};
      errno = 0;
      if (::fstat(Context.SourceFD, &InputStatus) != 0) {
        return errno != 0 ? errno : EIO;
      }
      if (!S_ISREG(InputStatus.st_mode) || InputStatus.st_size < 0) {
        return Context.BorrowedManagedSource ? ESTALE : EIO;
      }
      const std::uint64_t InputSize = static_cast<std::uint64_t>(InputStatus.st_size);
      const std::uint64_t InputBegin = Context.InputOffset != nullptr ? static_cast<std::uint64_t>(*Context.InputOffset) : 0;
      const std::uint64_t InputLength = Context.InputOffset == nullptr
        ? InputSize
        : (InputBegin >= InputSize ? 0 : std::min(Context.Count, InputSize - InputBegin));
      return WriteBackFileTransferSource(CurrentMappings, Context.SourceFD, Context.BorrowedManagedSource, InputStatus,
                                         InputBegin, InputLength);
    };

    const auto ManagedSendfileOperation = [](int OutputFD, void* Opaque) noexcept -> ssize_t {
      const auto& Context = *static_cast<const ManagedSendfileContext*>(Opaque);
      const auto* Session = WasmAuxiliaryFileMappingScope::Current();
      if (Session == nullptr || !Session->Writable || !Session->Client ||
          !MatchesManagedWritableFileSnapshot(OutputFD, Context.OutputStatus)) {
        errno = ESTALE;
        return -1;
      }
      if (Context.BorrowedManagedSource && WafexBorrowedReadFDIsStale(Context.SourceFD)) {
        errno = ESTALE;
        return -1;
      }

      return RunManagedFileWriteTransaction(Session->Client, OutputFD, [&]() noexcept -> ssize_t {
        if (!MatchesManagedWritableFileSnapshot(OutputFD, Context.OutputStatus) ||
            (Context.BorrowedManagedSource && WafexBorrowedReadFDIsStale(Context.SourceFD))) {
          errno = ESTALE;
          return -1;
        }
        return static_cast<ssize_t>(RawSendfile64(Context.SourceFD, OutputFD, Context.InputOffset, Context.Count));
      });
    };

    // The trusted scope keeps the borrowed output descriptor live through this
    // transaction. UnpositionedWriteStableFile reads bytes through mapping-owned
    // FileSource descriptors; it uses the borrowed fd only for metadata checks.
    const long Result = static_cast<long>(UnpositionedWriteStableFile(Frame, Handler, Destination.Get(), Count,
                                                                       ManagedSendfileOperation, &Context,
                                                                       PrepareManagedSendfile));
    if (Result < 0) {
      errno = ErrorFromNegativeResult(static_cast<int>(Result));
      return -1;
    }
    return Result;
  }

  const auto CallHost = [&](int HostSourceFD, int HostDestinationFD) noexcept {
    if (BorrowedManagedSource && WafexBorrowedReadFDIsStale(HostSourceFD)) {
      errno = ESTALE;
      return -1L;
    }
    return RawSendfile64(HostSourceFD, HostDestinationFD, InputOffset, Count);
  };
  // A borrowed managed source avoids closing an internal duplicate, which
  // would release this process's POSIX locks on the inode. The destination
  // remains pinned as before so staging and readback stay bound to its inode.
  return TransferToImplicitFilePosition(Frame, Handler, Source.Get(), Destination.Get(), true, BorrowedManagedSource,
                                        BorrowedManagedDestination,
                                        InputOffset, Count, CallHost);
}

long WafexSendfileStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t OutFD,
                           std::int32_t InFD, std::int64_t* InputOffset, std::uint64_t Count) noexcept {
  if (Count == 0 || Frame == nullptr) {
    return RawSendfile64(InFD, OutFD, InputOffset, Count);
  }
  if (const auto Result = TrySendfileToRegularFile(Frame, Handler, InFD, OutFD, InputOffset, Count)) {
    return *Result;
  }

  // Pipes and sockets keep their source-only synchronization. Their transfer
  // can block while a peer changes a mapping, so run it outside the VMA lock.
  int StableInFD = -1;
  bool BorrowedStableInFD = false;
  const std::uint64_t PrepareResult = WafexPrepareSendfileInputSync(Frame, Handler, OutFD, InFD, InputOffset, Count,
                                                                     StableInFD, BorrowedStableInFD);
  if (PrepareResult != 0) {
    const int Error = static_cast<int>(-static_cast<std::int64_t>(PrepareResult));
    errno = Error > 0 ? Error : EIO;
    return -1;
  }
  const ScopedFileDescriptor Source {BorrowedStableInFD ? -1 : StableInFD};
  if (BorrowedStableInFD && WafexBorrowedReadFDIsStale(StableInFD)) {
    errno = ESTALE;
    return -1;
  }
  return RawSendfile64(StableInFD >= 0 ? StableInFD : InFD, OutFD, InputOffset, Count);
}

long WafexCopyFileRangeStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t InFD,
                                std::int64_t* InputOffset, std::int32_t OutFD, std::int64_t* OutputOffset,
                                std::uint64_t Length, std::uint32_t Flags) noexcept {
  static_assert(sizeof(long) == sizeof(std::uint64_t));
  auto CallHost = [&](int StableInFD, int StableOutFD) noexcept {
    errno = 0;
    return ::syscall(
        static_cast<long>(SYS_copy_file_range), static_cast<long>(StableInFD),
        static_cast<long>(reinterpret_cast<std::uintptr_t>(InputOffset)),
        static_cast<long>(StableOutFD),
        static_cast<long>(reinterpret_cast<std::uintptr_t>(OutputOffset)),
        static_cast<long>(Length), static_cast<long>(Flags));
  };

  // Keep the exact host path for requests that cannot be staged for file mapping updates.
  if (Frame == nullptr || Handler == nullptr || Frame->Thread == nullptr ||
      Frame->WasmAddressSpace == nullptr || Length == 0 || Flags != 0 ||
      (InputOffset != nullptr &&
       (*InputOffset < 0 ||
        Length >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() - *InputOffset))) ||
      (OutputOffset != nullptr &&
       (*OutputOffset < 0 ||
        Length >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() - *OutputOffset)))) {
    return CallHost(InFD, OutFD);
  }

  bool PermissionsEnabled{};
  {
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    PermissionsEnabled =
        Frame->WasmAddressSpace->PermissionsEnabledLocked(MemoryGuard);
  }
  if (!PermissionsEnabled) {
    return CallHost(InFD, OutFD);
  }

  if (OutputOffset == nullptr) {
    // Check the original destination before dup can allocate its number.
    struct stat CandidateStatus {};
    errno = 0;
    if (::fstat(OutFD, &CandidateStatus) != 0 || !S_ISREG(CandidateStatus.st_mode) || CandidateStatus.st_size < 0) {
      return CallHost(InFD, OutFD);
    }
    const bool ManagedDestinationCandidate = IsManagedCopyFileRangeDestination(OutFD, CandidateStatus);

    const bool BorrowedManagedSource = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(InFD);
    int SourceFD = InFD;
    if (!BorrowedManagedSource) {
      errno = 0;
      SourceFD = ::fcntl(InFD, F_DUPFD_CLOEXEC, 0);
      if (SourceFD < 0) {
        const int PinError = errno;
        if (ManagedDestinationCandidate && IsSameFilesystemRegularCopySource(InFD, CandidateStatus)) {
          errno = PinError;
          return -1;
        }
        // Preserve the original syscall under descriptor pressure. This fallback
        // cannot synchronize the source mapping because it has no stable pin.
        return CallHost(InFD, OutFD);
      }
    }
    ScopedFileDescriptor StableInFD {SourceFD, !BorrowedManagedSource};
    if (!BorrowedManagedSource && SourceFD == OutFD) {
      // The caller's destination closed after the check. Our source pin is
      // occupying its old descriptor number and cannot serve as destination.
      return CallHost(SourceFD, -1);
    }

    struct stat InputStatus {};
    errno = 0;
    if (::fstat(SourceFD, &InputStatus) != 0 || !S_ISREG(InputStatus.st_mode) || InputStatus.st_size < 0) {
      return CallHost(SourceFD, OutFD);
    }
    errno = 0;
    const int InputFlags = ::fcntl(SourceFD, F_GETFL);
    if (InputFlags < 0 || (InputFlags & O_ACCMODE) == O_WRONLY
#ifdef O_PATH
        || (InputFlags & O_PATH) != 0
#endif
#ifdef O_DIRECT
        || (InputFlags & O_DIRECT) != 0
#endif
    ) {
      return CallHost(SourceFD, OutFD);
    }
    const bool BorrowedManagedDestination = ManagedDestinationCandidate;
    errno = 0;
    const int StableOutputNumber = BorrowedManagedDestination ? OutFD : ::fcntl(OutFD, F_DUPFD_CLOEXEC, 0);
    const ScopedFileDescriptor StableOutFD {StableOutputNumber, !BorrowedManagedDestination};
    const int DestinationFD = StableOutFD.Get() >= 0 ? StableOutFD.Get() : OutFD;
    struct stat OutputStatus {};
    if (::fstat(DestinationFD, &OutputStatus) != 0 || !S_ISREG(OutputStatus.st_mode) || OutputStatus.st_size < 0 ||
        InputStatus.st_dev != OutputStatus.st_dev) {
      if (BorrowedManagedDestination) {
        errno = ESTALE;
        return -1;
      }
      return CallHost(SourceFD, DestinationFD);
    }
    const int OutputFlags = ::fcntl(DestinationFD, F_GETFL);
    if (OutputFlags < 0 || (OutputFlags & O_ACCMODE) == O_RDONLY || (OutputFlags & O_APPEND) != 0
#ifdef O_PATH
        || (OutputFlags & O_PATH) != 0
#endif
#ifdef O_DIRECT
        || (OutputFlags & O_DIRECT) != 0
#endif
    ) {
      return CallHost(SourceFD, DestinationFD);
    }

    const auto CallManagedDestinationHost = [&](int HostSourceFD, int HostDestinationFD) noexcept {
      if (!BorrowedManagedDestination) {
        return CallHost(HostSourceFD, HostDestinationFD);
      }
      const auto* Session = WasmAuxiliaryFileMappingScope::Current();
      if (Session == nullptr || !Session->Writable || !Session->Client ||
          !MatchesManagedWritableFileSnapshot(HostDestinationFD, CandidateStatus) ||
          (BorrowedManagedSource && WafexBorrowedReadFDIsStale(HostSourceFD))) {
        errno = ESTALE;
        return -1L;
      }
      return static_cast<long>(RunManagedFileWriteTransaction(Session->Client, HostDestinationFD, [&]() noexcept -> ssize_t {
        if (!MatchesManagedWritableFileSnapshot(HostDestinationFD, CandidateStatus) ||
            (BorrowedManagedSource && WafexBorrowedReadFDIsStale(HostSourceFD))) {
          errno = ESTALE;
          return -1;
        }
        return static_cast<ssize_t>(CallHost(HostSourceFD, HostDestinationFD));
      }));
    };

    const auto CallManagedSourceHost = [&](int HostSourceFD, int HostDestinationFD) noexcept {
      if (BorrowedManagedSource && WafexBorrowedReadFDIsStale(HostSourceFD)) {
        errno = ESTALE;
        return -1L;
      }
      return CallManagedDestinationHost(HostSourceFD, HostDestinationFD);
    };
    // The trusted scope keeps a borrowed OutFD live while the write helper
    // performs its post-operation metadata check. Closing an internal dup here
    // would release this process's POSIX record locks on the managed inode.
    return TransferToImplicitFilePosition(Frame, Handler, SourceFD, DestinationFD,
                                          StableOutFD.Get() >= 0 || BorrowedManagedDestination,
                                          BorrowedManagedSource, BorrowedManagedDestination, InputOffset, Length,
                                          CallManagedSourceHost);
  }

  const std::uint64_t OutputBegin = static_cast<std::uint64_t>(*OutputOffset);
  const std::uint64_t RequestedEnd = OutputBegin + Length;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Overlays;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> MutationMappings;
  std::vector<GuestInvalidationRange> MappingInvalidations;
  std::vector<PartialPageTail> PartialPageTails;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedFileChunks;
  std::vector<CowPageRange> CowRangesToClear;
  std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState>> StatesToSync;
  std::vector<FileTransferRange> ReadbackRanges;
  GuestFileByteMutationPlan ByteMutationPlan;
  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> ReadbackSource;
  std::shared_ptr<const void> RetiredSnapshot;
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  bool HasPreparedOverlays {};
  bool HasMatchingSharedMappings {};
  bool ZeroNewlyExposedBytes {true};
  std::uint64_t OldSize {};
  std::uint64_t NewSize {};
  std::uint64_t RoundedOldSize {};
  std::uint64_t RoundedMaximumSize {};
  std::uint64_t ActualLength {};
  struct stat FileStatus {};
  struct statfs FilesystemStatus {};
  PreparedGrowthCacheRollback GrowthCacheRollback;
  long HostResult {};

  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);

    // The first fstat only determines whether destination mapping work is
    // needed. Source dirty ranges are considered after mapping capture; when
    // the destination is unmapped, the original syscall still runs once
    // without a destination dup or position query.
    struct stat CandidateStatus {};
    errno = 0;
    if (::fstat(OutFD, &CandidateStatus) != 0 || !S_ISREG(CandidateStatus.st_mode) || CandidateStatus.st_size < 0) {
      return CallHost(InFD, OutFD);
    }
    const bool ManagedDestinationCandidate = IsManagedCopyFileRangeDestination(OutFD, CandidateStatus);

    // Pin ordinary sources before classification. Borrow a trusted managed
    // source so closing an internal duplicate cannot release process POSIX
    // locks on its inode.
    const bool BorrowedManagedSource = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(InFD);
    int SourceFD = InFD;
    if (!BorrowedManagedSource) {
      errno = 0;
      SourceFD = ::fcntl(InFD, F_DUPFD_CLOEXEC, 0);
      if (SourceFD < 0) {
        const int PinError = errno;
        if (ManagedDestinationCandidate && IsSameFilesystemRegularCopySource(InFD, CandidateStatus)) {
          errno = PinError;
          return -1;
        }
        // Preserve the preexisting resource-pressure fallback: the kernel owns
        // this one copy attempt, but this path cannot synchronize mapped bytes.
        return CallHost(InFD, OutFD);
      }
    }
    ScopedFileDescriptor StableInFD {SourceFD, !BorrowedManagedSource};

    // Only stage the mapping-aware path for ordinary readable-source and
    // writable-destination files. Leave descriptor-mode and file-type errors
    // to the single real syscall so they retain the kernel's error ordering.
    struct stat InputStatus {};
    errno = 0;
    if (::fstat(SourceFD, &InputStatus) != 0 || !S_ISREG(InputStatus.st_mode) || InputStatus.st_size < 0) {
      return CallHost(SourceFD, OutFD);
    }
    errno = 0;
    const int InputFlags = ::fcntl(SourceFD, F_GETFL);
    if (InputFlags < 0 || (InputFlags & O_ACCMODE) == O_WRONLY
#ifdef O_PATH
        || (InputFlags & O_PATH) != 0
#endif
#ifdef O_DIRECT
        || (InputFlags & O_DIRECT) != 0
#endif
    ) {
      return CallHost(SourceFD, OutFD);
    }
    errno = 0;
    const int OutputFlags = ::fcntl(OutFD, F_GETFL);
    if (OutputFlags < 0 || (OutputFlags & O_ACCMODE) == O_RDONLY || (OutputFlags & O_APPEND) != 0
#ifdef O_PATH
        || (OutputFlags & O_PATH) != 0
#endif
#ifdef O_DIRECT
        || (OutputFlags & O_DIRECT) != 0
#endif
    ) {
      return CallHost(SourceFD, OutFD);
    }
    if (static_cast<std::uint64_t>(InputStatus.st_dev) != static_cast<std::uint64_t>(CandidateStatus.st_dev)) {
      // Generic cross-superblock copies may be rejected before file mutation.
      // Keep that decision and any filesystem-specific copy implementation in
      // the original syscall path.
      return CallHost(SourceFD, OutFD);
    }
    if (InputStatus.st_dev == CandidateStatus.st_dev && InputStatus.st_ino == CandidateStatus.st_ino) {
      if (InputOffset != nullptr) {
        const std::uint64_t SourceOffset = static_cast<std::uint64_t>(*InputOffset);
        const std::uint64_t SourceSize = static_cast<std::uint64_t>(InputStatus.st_size);
        const std::uint64_t MaximumCopy = SourceOffset >= SourceSize ? 0 : std::min(Length, SourceSize - SourceOffset);
        if (MaximumCopy == 0) {
          return CallHost(SourceFD, OutFD);
        }
        if (MaximumCopy != 0 && *OutputOffset < *InputOffset + static_cast<std::int64_t>(MaximumCopy) &&
            *InputOffset < *OutputOffset + static_cast<std::int64_t>(MaximumCopy)) {
          // Linux rejects overlapping same-file ranges. Keep its exact ordering
          // rather than allowing transaction preparation to mask that error.
          return CallHost(SourceFD, OutFD);
        }
      }
    }
    const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(CurrentMappings);
    if (CaptureResult != 0) {
      errno = ErrorFromNegativeResult(CaptureResult);
      return -1;
    }

    // Explicit input offsets identify the source byte range independently of
    // the source open-file-description position. With an implicit input offset,
    // flush dirty bytes throughout the file without inspecting or moving f_pos;
    // the one real syscall below still atomically consumes that position. The
    // source writeback is buffered (no fsync), and may remain visible if a later
    // destination-side preparation or copy fails.
    {
      const std::uint64_t InputSize = static_cast<std::uint64_t>(InputStatus.st_size);
      const std::uint64_t InputBegin = InputOffset != nullptr ? static_cast<std::uint64_t>(*InputOffset) : 0;
      const std::uint64_t InputLength = InputOffset == nullptr
        ? InputSize
        : (InputBegin >= InputSize ? 0 : std::min(Length, InputSize - InputBegin));
      const int SyncError = WriteBackFileTransferSource(CurrentMappings, SourceFD, BorrowedManagedSource, InputStatus,
                                                       InputBegin, InputLength);
      if (SyncError != 0) {
        errno = SyncError;
        return -1;
      }
    }

    const bool HasCandidateMapping = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return IsSameRegularFile(Existing, CandidateStatus);
    });
    if (!HasCandidateMapping) {
      const bool BorrowedManagedDestination = ManagedDestinationCandidate;
      if (!BorrowedManagedDestination) {
        return CallHost(SourceFD, OutFD);
      }
      const auto* Session = WasmAuxiliaryFileMappingScope::Current();
      if (Session == nullptr || !Session->Writable || !Session->Client ||
          (BorrowedManagedSource && WafexBorrowedReadFDIsStale(SourceFD))) {
        errno = ESTALE;
        return -1;
      }
      return RunManagedFileWriteTransaction(Session->Client, OutFD, [&]() noexcept -> ssize_t {
        if (!MatchesManagedWritableFileSnapshot(OutFD, CandidateStatus) ||
            (BorrowedManagedSource && WafexBorrowedReadFDIsStale(SourceFD))) {
          errno = ESTALE;
          return -1;
        }
        return static_cast<ssize_t>(CallHost(SourceFD, OutFD));
      });
    }

    // Keep the destination file alive across the host transfer and cache
    // readback. A managed destination uses the scope-protected original fd;
    // duplicating and closing it would release process POSIX locks. Ordinary
    // MAP_SHARED/MAP_PRIVATE sources retain their own readback fd, so the guest
    // output fd may be O_WRONLY.
    const bool BorrowedManagedDestination = ManagedDestinationCandidate;
    errno = 0;
    const int DuplicatedFD = BorrowedManagedDestination ? OutFD : ::fcntl(OutFD, F_DUPFD_CLOEXEC, 0);
    if (DuplicatedFD < 0) {
      return -1;
    }
    ScopedFileDescriptor StableOutFD {DuplicatedFD, !BorrowedManagedDestination};
    errno = 0;
    if (::fstat(StableOutFD.Get(), &FileStatus) != 0 || !S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      if (BorrowedManagedDestination) {
        errno = ESTALE;
        return -1;
      }
      return CallHost(SourceFD, StableOutFD.Get());
    }
    if (!std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
          return IsSameRegularFile(Existing, FileStatus);
        })) {
      if (BorrowedManagedDestination) {
        errno = ESTALE;
        return -1;
      }
      return CallHost(SourceFD, StableOutFD.Get());
    }

    for (const auto& Existing : CurrentMappings) {
      if (IsSameRegularFile(Existing, FileStatus) && Existing.FileSource &&
          IsRegularSendfileEndpoint(Existing.FileSource->GetFileDescriptor(), false)) {
        ReadbackSource = Existing.FileSource;
        break;
      }
    }

    OldSize = static_cast<std::uint64_t>(FileStatus.st_size);
    NewSize = std::max(OldSize, RequestedEnd);
    if (!RoundGuestFileSize(OldSize, RoundedOldSize) || !RoundGuestFileSize(NewSize, RoundedMaximumSize)) {
      errno = EOVERFLOW;
      return -1;
    }

    try {
      const std::size_t MappingCount = CurrentMappings.size();
      if (MappingCount > std::numeric_limits<std::size_t>::max() / 2) {
        errno = ENOMEM;
        return -1;
      }
      Overlays.reserve(MappingCount);
      MappingInvalidations.reserve(MappingCount * 2);
      PartialPageTails.reserve(MappingCount);
      CowRangesToClear.reserve(MappingCount);
      StatesToSync.reserve(MappingCount);
      MutationMappings.reserve(MappingCount * 2);
      ReadbackRanges.reserve(MappingCount * 2);
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return -1;
    } catch (const std::length_error&) {
      errno = ENOMEM;
      return -1;
    }

    if (NewSize > OldSize) {
      GrowthCacheRollback.Arm(Frame->WasmAddressSpace->GetSharedFileBacking(), static_cast<std::uint64_t>(FileStatus.st_dev),
                              static_cast<std::uint64_t>(FileStatus.st_ino), RoundedOldSize, RoundedMaximumSize);
      errno = 0;
      if (::fstatfs(StableOutFD.Get(), &FilesystemStatus) != 0) {
        return -1;
      }
      ZeroNewlyExposedBytes = static_cast<unsigned long>(FilesystemStatus.f_type) != TMPFS_MAGIC;
      int PrepareResult {};
      try {
        PrepareResult = PrepareFileSizeMappings(FileStatus, NewSize, CurrentMappings, Overlays, MappingInvalidations,
                                                PartialPageTails, Frame->WasmAddressSpace->GetSharedFileBacking(),
                                                CowRangesToClear, StatesToSync, ZeroNewlyExposedBytes);
      } catch (const std::bad_alloc&) {
        errno = ENOMEM;
        return -1;
      } catch (const std::length_error&) {
        errno = ENOMEM;
        return -1;
      }
      if (PrepareResult != 0) {
        errno = ErrorFromNegativeResult(PrepareResult);
        return -1;
      }
    }

    HasPreparedOverlays = NewSize > OldSize && !Overlays.empty();
    if (HasPreparedOverlays) {
      const int PrepareResult = Frame->WasmAddressSpace->PrepareCurrentFileGrowthOverlays(
        Overlays, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), RoundedOldSize,
        RoundedMaximumSize, Prepared);
      if (PrepareResult != 0) {
        errno = ErrorFromNegativeResult(PrepareResult);
        return -1;
      }
    }

    try {
      MutationMappings.insert(MutationMappings.end(), CurrentMappings.begin(), CurrentMappings.end());
      MutationMappings.insert(MutationMappings.end(), Overlays.begin(), Overlays.end());
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return -1;
    } catch (const std::length_error&) {
      errno = ENOMEM;
      return -1;
    }

    const int PlanResult = WafexPrepareFileByteMutationPlan(MutationMappings, FileStatus, OutputBegin, Length, false,
                                                              ByteMutationPlan);
    if (PlanResult != 0) {
      errno = ErrorFromNegativeResult(PlanResult);
      return -1;
    }

    for (const auto& Existing : MutationMappings) {
      if (!IsSameRegularFile(Existing, FileStatus)) {
        continue;
      }
      if (BorrowedManagedDestination && IsManagedWritableAuxiliaryFileMapping(Existing, FileStatus)) {
        // EndFileWrite refreshes these broker-owned shared pages. Keep ordinary
        // and private aliases in the staged readback set below.
        continue;
      }
      if (Existing.Length == 0 || Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.FileOffset) {
        errno = EOPNOTSUPP;
        return -1;
      }
      const std::uint64_t MappingEnd = Existing.FileOffset + Existing.Length;
      const std::uint64_t Begin = std::max(OutputBegin, Existing.FileOffset);
      const std::uint64_t End = std::min(RequestedEnd, MappingEnd);
      if (Begin < End) {
        ReadbackRanges.push_back({Begin, End});
      }
    }
    std::sort(ReadbackRanges.begin(), ReadbackRanges.end(), [](const auto& Left, const auto& Right) {
      return Left.Begin < Right.Begin || (Left.Begin == Right.Begin && Left.End < Right.End);
    });
    std::size_t MergedCount {};
    for (const FileTransferRange& Range : ReadbackRanges) {
      if (MergedCount != 0 && Range.Begin <= ReadbackRanges[MergedCount - 1].End) {
        ReadbackRanges[MergedCount - 1].End = std::max(ReadbackRanges[MergedCount - 1].End, Range.End);
      } else {
        ReadbackRanges[MergedCount++] = Range;
      }
    }
    ReadbackRanges.resize(MergedCount);

    if (!ReadbackRanges.empty()) {
      if (!ReadbackSource || ReadbackSource->GetFileDescriptor() < 0 || ReadbackSource->GetDevice() != static_cast<std::uint64_t>(FileStatus.st_dev) ||
          ReadbackSource->GetInode() != static_cast<std::uint64_t>(FileStatus.st_ino)) {
        errno = EOPNOTSUPP;
        return -1;
      }
      const int CollectResult = Frame->WasmAddressSpace->GetSharedFileBacking().CollectFileChunks(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        errno = ErrorFromNegativeResult(CollectResult);
        return -1;
      }
    }

    HasMatchingSharedMappings = std::any_of(CurrentMappings.begin(), CurrentMappings.end(), [&](const auto& Existing) {
      return Existing.Shared && IsSameRegularFile(Existing, FileStatus);
    });
    if (HasMatchingSharedMappings && SharedFileChunks.empty()) {
      const int CollectResult = Frame->WasmAddressSpace->GetSharedFileBacking().CollectFileChunks(
        static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), SharedFileChunks);
      if (CollectResult != 0) {
        errno = ErrorFromNegativeResult(CollectResult);
        return -1;
      }
    }

    if (HasMatchingSharedMappings) {
      // Bring older guest stores into the file before copy_file_range writes
      // its output. The writeback is buffered and may remain visible if the
      // following host syscall fails. New stores after this point remain dirty
      // and are preserved by the readback merge below.
      const std::uint64_t SyncResult = FEX::HLE::WafexWriteBackSharedFileRange(
        CurrentMappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), OutputBegin,
        Length, false);
      if (SyncResult != 0) {
        const int SignedSyncResult = static_cast<int>(static_cast<std::int64_t>(SyncResult));
        errno = ErrorFromNegativeResult(SignedSyncResult);
        return -1;
      }
    }

    if (BorrowedManagedSource && WafexBorrowedReadFDIsStale(SourceFD)) {
      errno = ESTALE;
      return -1;
    }
    if (BorrowedManagedDestination) {
      const auto* Session = WasmAuxiliaryFileMappingScope::Current();
      if (Session == nullptr || !Session->Writable || !Session->Client ||
          !MatchesManagedWritableFileSnapshot(StableOutFD.Get(), FileStatus)) {
        errno = ESTALE;
        return -1;
      }
      HostResult = static_cast<long>(RunManagedFileWriteTransaction(Session->Client, StableOutFD.Get(), [&]() noexcept -> ssize_t {
        if (!MatchesManagedWritableFileSnapshot(StableOutFD.Get(), FileStatus) ||
            (BorrowedManagedSource && WafexBorrowedReadFDIsStale(SourceFD))) {
          errno = ESTALE;
          return -1;
        }
        return static_cast<ssize_t>(CallHost(SourceFD, StableOutFD.Get()));
      }));
    } else {
      HostResult = CallHost(SourceFD, StableOutFD.Get());
    }
    if (HostResult <= 0) {
      return HostResult;
    }
    if (static_cast<std::uint64_t>(HostResult) > Length || static_cast<std::uint64_t>(HostResult) > RequestedEnd - OutputBegin) {
      std::abort();
    }
    ActualLength = static_cast<std::uint64_t>(HostResult);

    const std::uint64_t ActualEnd = OutputBegin + ActualLength;
    const std::uint64_t ActualSize = std::max(OldSize, ActualEnd);
    std::uint64_t RoundedActualSize {};
    if (!RoundGuestFileSize(ActualSize, RoundedActualSize) || RoundedActualSize > RoundedMaximumSize) {
      std::abort();
    }

    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      if (HasPreparedOverlays) {
        Frame->WasmAddressSpace->FinalizePreparedFileGrowth(Prepared, RoundedActualSize, MemoryGuard);
      }
      if (ZeroNewlyExposedBytes && ActualSize > OldSize) {
        const std::uint64_t ActualGrowth = ActualSize - OldSize;
        for (const PartialPageTail& Tail : PartialPageTails) {
          const std::uint64_t ClearLength = std::min(Tail.Length, ActualGrowth);
          if (ClearLength != 0 && !Tail.PrivateFileState->IsCowPage(Tail.PrivateFileImageOffset)) {
            std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Tail.HostAddress)), 0,
                        static_cast<std::size_t>(ClearLength));
          }
        }
      }
      if (HasMatchingSharedMappings) {
        Frame->WasmAddressSpace->GetSharedFileBacking().CommitFileSizeChange(SharedFileChunks, OldSize, ActualSize,
                                                                             RoundedActualSize, ZeroNewlyExposedBytes);
      }
      for (const CowPageRange& Range : CowRangesToClear) {
        if (Range.FileOffset < RoundedActualSize) {
          const std::uint64_t ClearLength = std::min(Range.Length, RoundedActualSize - Range.FileOffset);
          Range.PrivateFileState->ClearCowRange(Range.ImageOffset, ClearLength);
        }
      }
      for (const auto& State : StatesToSync) {
        State->SetObservedFileSize(ActualSize);
      }
    }

    std::array<std::byte, GuestPageSize> ReadbackBuffer {};
    for (const FileTransferRange& Range : ReadbackRanges) {
      std::uint64_t FileOffset = std::max(Range.Begin, OutputBegin);
      const std::uint64_t FileEnd = std::min(Range.End, ActualEnd);
      while (FileOffset < FileEnd) {
        const std::uint64_t PageRemaining = GuestPageSize - (FileOffset & GuestPageMask);
        const std::size_t Amount = static_cast<std::size_t>(
          std::min<std::uint64_t>(std::min<std::uint64_t>(ReadbackBuffer.size(), FileEnd - FileOffset), PageRemaining));
        std::size_t ReadBytes {};
        while (ReadBytes < Amount) {
          errno = 0;
          const ssize_t ReadResult = ::pread(ReadbackSource->GetFileDescriptor(), ReadbackBuffer.data() + ReadBytes,
                                             Amount - ReadBytes, static_cast<off_t>(FileOffset + ReadBytes));
          if (ReadResult < 0) {
            if (errno == EINTR) {
              continue;
            }
            ERROR_AND_DIE_FMT("Wasm copy_file_range committed bytes but mapped-file readback failed: errno=%d", errno);
          }
          if (ReadResult == 0) {
            ERROR_AND_DIE_FMT("Wasm copy_file_range committed bytes but mapped-file readback reached EOF early");
          }
          ReadBytes += static_cast<std::size_t>(ReadResult);
        }

        {
          FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
          Frame->WasmAddressSpace->GetSharedFileBacking().MergeInitializedBytesPreservingDirty(
            SharedFileChunks, FileOffset, std::span<const std::byte> {ReadbackBuffer.data(), Amount});
          const GuestFileByteMutation Mutation {GuestFileByteMutationKind::Copy, FileOffset, Amount,
                                                std::span<const std::byte> {ReadbackBuffer.data(), Amount}};
          WafexApplyFileByteMutation(Frame->WasmAddressSpace, {}, ByteMutationPlan, Mutation, Amount);
        }
        FileOffset += Amount;
      }
    }

    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      if (HasPreparedOverlays) {
        const int PublishResult = Frame->WasmAddressSpace->PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, MemoryGuard);
        if (PublishResult != 0) {
          std::abort();
        }
      }
      if (NewSize > OldSize) {
        GrowthCacheRollback.ResetSuffix(RoundedActualSize, MemoryGuard);
      }
    }

  }

  InvalidateSharedFileCodeRanges(Handler, Frame->Thread, ByteMutationPlan.CodeInvalidations, ActualLength);
  for (const auto& Range : MappingInvalidations) {
    Handler->InvalidateCodeRangeIfNecessary(Frame->Thread, Range.Base, Range.Length, false);
  }
  return HostResult;
}

uint64_t WafexTruncate(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, int64_t Length) {
  static_assert(sizeof(off_t) == sizeof(Length));
  // ksys_truncate rejects a negative length before it looks up the pathname.
  if (Length < 0) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  // ContextRuntime provides an address-space object even when the optional
  // software mapping backend is disabled. Query its mode under the memory
  // guard, and let that guard leave scope before any syscall below.
  if (!IsSoftwareAddressSpaceEnabled(Frame)) {
    return WithGuestPath(Frame, GuestPath, [Length](const char* HostPath) { return ::truncate(HostPath, static_cast<off_t>(Length)); });
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  SyscallHandler* Handler = _SyscallHandler;
  if (Handler == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EINVAL);
  }

  // Apply the normal rootfs prefix without pre-resolving symlinks. The O_PATH
  // open below lets the kernel perform the actual LOOKUP_FOLLOW operation.
  const auto EmulatedPath = Handler->FM.GetEmulatedPath(HostPath, false);
  const char* ResolvedPath = EmulatedPath.empty() ? HostPath : EmulatedPath.c_str();

#ifndef O_PATH
#error "Wasm pathname truncation requires O_PATH support"
#endif
  errno = 0;
  const int PathFD = ::open(ResolvedPath, O_PATH | O_CLOEXEC);
  if (PathFD < 0) {
    return HostErrorResult();
  }
  ScopedFileDescriptor StablePathFD {PathFD};

  return TruncateStableFile(Frame, Handler, StablePathFD.Get(), Length, true, CallHostTruncateViaPathFD);
}

uint64_t WafexFtruncate(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int32_t FD, int64_t Length) {
  return TruncateStableFile(Frame, Handler, FD, Length, false, CallHostFtruncate);
}

uint64_t WafexChown(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, uid_t Owner, gid_t Group) {
  return WithGuestPath(Frame, GuestPath, [Owner, Group](const char* HostPath) { return ::chown(HostPath, Owner, Group); });
}

uint64_t WafexLchown(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, uid_t Owner, gid_t Group) {
  return WithGuestPath(Frame, GuestPath, [Owner, Group](const char* HostPath) { return ::lchown(HostPath, Owner, Group); });
}
} // namespace FEX::HLE
