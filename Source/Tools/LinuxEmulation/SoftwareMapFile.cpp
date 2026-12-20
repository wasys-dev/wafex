// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestFileMappings.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Tools/LinuxEmulation/FileVerity.h"
#include "Tools/LinuxEmulation/PrivateFileMapping.h"
#include "Tools/LinuxEmulation/SoftwareMappings.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr std::uint32_t LinuxMapTypeMask = 0x0f;
  constexpr std::uint32_t LinuxMapSharedValidate = 0x03;
  constexpr std::uint32_t LinuxMapFixedNoReplace = 0x100000;
  constexpr std::uint32_t LinuxMapNoReserve = 0x4000;
  constexpr std::uint32_t LinuxMapPopulate = 0x8000;
  constexpr std::uint32_t LinuxMapNonBlock = 0x10000;
  constexpr std::uint32_t LinuxMapStack = 0x20000;
  constexpr std::uint32_t LinuxMapDenyWrite = 0x800;
  constexpr std::uint32_t LinuxMapExecutable = 0x1000;
  constexpr std::uint32_t LinuxMapLocked = 0x2000;
  constexpr std::uint32_t LinuxMapGrowDown = 0x100;
  constexpr std::uint32_t LinuxMapHugeTLB = 0x40000;
  constexpr std::uint32_t LinuxMapSync = 0x80000;
  constexpr std::uint64_t GuestPageSize = 4096;

  static_assert(sizeof(off_t) == sizeof(std::int64_t));

  std::uint64_t ErrorResult(int Error) noexcept {
    return static_cast<std::uint64_t>(-Error);
  }

  bool IsAuxiliaryBrokerUnavailable(int Error) noexcept {
    return Error == ENOSPC || Error == ENOTCONN || Error == ECONNRESET || Error == EPIPE;
  }

  class ScopedFileDescriptor final {
  public:
    explicit ScopedFileDescriptor(int FD) noexcept
      : FD {FD} {}

    ~ScopedFileDescriptor() noexcept {
      const int SavedErrno = errno;
      if (FD >= 0) {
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
  };

  bool IsEligibleForAuxiliaryMapping(std::int32_t FD, bool Shared, int Protection,
                                    const WasmAuxiliaryFileMappingSession* Auxiliary) noexcept {
    if (FD < 0 || !Shared || Auxiliary == nullptr || Auxiliary->Writable || !Auxiliary->Memory || !Auxiliary->Client ||
        (Protection & (PROT_WRITE | PROT_EXEC)) != 0) {
      return false;
    }

    const int SavedErrno = errno;
    bool Eligible = false;
    const int FileFlags = ::fcntl(FD, F_GETFL);
    bool ReadOnly = FileFlags >= 0 && (FileFlags & O_ACCMODE) == O_RDONLY;
#ifdef O_PATH
    if (FileFlags >= 0 && (FileFlags & O_PATH) != 0) {
      ReadOnly = false;
    }
#endif

#if defined(ST_NOEXEC)
    if (ReadOnly) {
      struct statvfs FileSystem {};
      if (::fstatvfs(FD, &FileSystem) == 0 && (FileSystem.f_flag & ST_NOEXEC) != 0) {
        Eligible = FEXCore::CPU::HasWasmFileVerity(FD);
      }
    }
#else
    (void)ReadOnly;
#endif

    errno = SavedErrno;
    return Eligible;
  }

  bool IsEligibleForWritableAuxiliaryMapping(std::int32_t FD, bool Shared, int Protection,
                                             const WasmAuxiliaryFileMappingSession* Auxiliary) noexcept {
    if (FD < 0 || !Shared || Auxiliary == nullptr || !Auxiliary->Writable || !Auxiliary->ManagedFileIdentity ||
        !Auxiliary->Memory || !Auxiliary->Client || (Protection & PROT_EXEC) != 0) {
      return false;
    }

    const int SavedErrno = errno;
    struct stat FileStatus {};
    const bool Eligible = ::fstat(FD, &FileStatus) == 0 && S_ISREG(FileStatus.st_mode) &&
                          static_cast<std::uint64_t>(FileStatus.st_dev) == Auxiliary->ManagedFileIdentity->first &&
                          static_cast<std::uint64_t>(FileStatus.st_ino) == Auxiliary->ManagedFileIdentity->second;
    errno = SavedErrno;
    return Eligible;
  }
} // namespace

std::uint64_t WasmMapGuestPrivateFile(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                      FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address, std::uint64_t Length,
                                      int Protection, int Flags, std::int32_t FD, std::int64_t Offset,
                                      std::uint64_t GuestAddressLimit,
                                      const WasmAuxiliaryFileMappingSession* Auxiliary) {
  if (Context == nullptr || Handler == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (Length == 0) {
    return ErrorResult(EINVAL);
  }

  const std::uint32_t MapFlags = static_cast<std::uint32_t>(Flags);
  const std::uint32_t MapType = MapFlags & LinuxMapTypeMask;
  const bool Shared = MapType == static_cast<std::uint32_t>(MAP_SHARED) || MapType == LinuxMapSharedValidate;
  if ((MapType != static_cast<std::uint32_t>(MAP_PRIVATE) && !Shared) || (MapFlags & MAP_ANONYMOUS) != 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  if ((MapFlags & LinuxMapLocked) != 0 || (MapFlags & LinuxMapHugeTLB) != 0 || (MapFlags & LinuxMapGrowDown) != 0 ||
      (MapFlags & LinuxMapSync) != 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  constexpr std::uint32_t IgnoredHintFlags =
    LinuxMapNoReserve | LinuxMapPopulate | LinuxMapNonBlock | LinuxMapStack | LinuxMapDenyWrite | LinuxMapExecutable;
  constexpr std::uint32_t SupportedFlags = LinuxMapTypeMask | MAP_FIXED | LinuxMapFixedNoReplace | X86_64_MAP_32BIT | IgnoredHintFlags;
  const std::uint32_t UnknownFlags = MapFlags & ~SupportedFlags;
  // Preserve Linux's legacy MAP_SHARED treatment of unknown flag bits;
  // MAP_SHARED_VALIDATE rejects them with EOPNOTSUPP.
  if (UnknownFlags != 0 && MapType != static_cast<std::uint32_t>(MAP_SHARED)) {
    return ErrorResult(EOPNOTSUPP);
  }

  const bool Fixed = (MapFlags & MAP_FIXED) != 0;
  const bool NoReplace = (MapFlags & LinuxMapFixedNoReplace) != 0;
  const bool NeedsGuestPlacement = !Fixed && !NoReplace;
  const std::uint64_t PlacementAddressLimit =
    NeedsGuestPlacement && GuestAddressLimit == 0 ? SyscallHandler::TASK_MAX_64BIT : GuestAddressLimit;

  if (Length > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
    return ErrorResult(ENOMEM);
  }
  const std::uint64_t RoundedLength = (Length + GuestPageSize - 1) & ~(GuestPageSize - 1);
  if (Fixed || NoReplace) {
    if (Address >= SyscallHandler::TASK_MAX_64BIT || RoundedLength > SyscallHandler::TASK_MAX_64BIT - Address) {
      return ErrorResult(ENOMEM);
    }
    if (GuestAddressLimit != 0 && (Address >= GuestAddressLimit || RoundedLength > GuestAddressLimit - Address)) {
      return ErrorResult(ENOMEM);
    }
  }

  if ((Protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0) {
    return ErrorResult(EINVAL);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  if (Offset < 0 || (static_cast<std::uint64_t>(Offset) & (GuestPageSize - 1)) != 0) {
    return ErrorResult(EINVAL);
  }
  if (static_cast<std::uint64_t>(Offset) > std::numeric_limits<std::uint64_t>::max() - RoundedLength) {
    return ErrorResult(EOVERFLOW);
  }
  if ((Fixed || NoReplace) && (Address & (GuestPageSize - 1)) != 0) {
    return ErrorResult(EINVAL);
  }
  std::uint32_t AddressSpaceProtection {};
  if ((Protection & PROT_READ) != 0) {
    AddressSpaceProtection |= FEXCore::CPU::WasmGuestAddressSpace::Read;
  }
  if ((Protection & PROT_WRITE) != 0) {
    AddressSpaceProtection |= FEXCore::CPU::WasmGuestAddressSpace::Write;
  }
  if ((Protection & PROT_EXEC) != 0) {
    AddressSpaceProtection |= FEXCore::CPU::WasmGuestAddressSpace::Execute;
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace {};
  try {
    AddressSpace = &ContextImpl->GetWasmAddressSpace();
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  }

  if (Auxiliary == nullptr) {
    Auxiliary = WasmAuxiliaryFileMappingScope::Current();
  }
  const bool WritableAuxiliarySelected =
    IsEligibleForWritableAuxiliaryMapping(FD, Shared, Protection, Auxiliary);
  std::optional<ScopedFileDescriptor> StableFDOwner;
  int StableFD = FD;
  if (!WritableAuxiliarySelected) {
    errno = 0;
    const int DuplicatedFD = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
    if (DuplicatedFD < 0) {
      return ErrorResult(errno != 0 ? errno : EBADF);
    }
    StableFDOwner.emplace(DuplicatedFD);
    StableFD = DuplicatedFD;
  }
  const auto* EligibleAuxiliary =
    WritableAuxiliarySelected
      ? Auxiliary
      : (IsEligibleForAuxiliaryMapping(StableFD, Shared, Protection, Auxiliary) ? Auxiliary : nullptr);

  std::optional<WasmAnonymousMapping> Mapping;
  std::optional<SyscallHandler::LateApplyExtendedVolatileMetadata> LateMetadata;
  std::optional<FEXCore::ExecutableFileSectionInfo> CachedSection;
  std::shared_ptr<const void> RetiredSnapshot;
  bool PendingResourceDeletion {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    std::vector<std::pair<std::uint64_t, std::uint64_t>> ExistingVMARanges;
    if (NeedsGuestPlacement) {
      try {
        ExistingVMARanges.reserve(Handler->VMATracking.VMAs.size());
        for (const auto& [Base, VMA] : Handler->VMATracking.VMAs) {
          ExistingVMARanges.emplace_back(Base, VMA.Length);
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    }

    errno = 0;
    Mapping = PrepareWasmPrivateFileMapping(*AddressSpace, Address, Length, AddressSpaceProtection, Fixed, NoReplace, StableFD,
                                            Offset, Shared, PlacementAddressLimit, ExistingVMARanges, EligibleAuxiliary);
    if (!Mapping) {
      const int AuxiliaryError = errno != 0 ? errno : ENOMEM;
      if (EligibleAuxiliary != nullptr && !WritableAuxiliarySelected && IsAuxiliaryBrokerUnavailable(AuxiliaryError)) {
        // Auxiliary preparation is transactional and has not published the
        // guest map. Retry through the ordinary shared-file backing with the
        // same stable descriptor and placement snapshot.
        errno = 0;
        Mapping = PrepareWasmPrivateFileMapping(*AddressSpace, Address, Length, AddressSpaceProtection, Fixed, NoReplace,
                                                StableFD, Offset, Shared, PlacementAddressLimit, ExistingVMARanges, nullptr);
      }
      if (!Mapping) {
        return ErrorResult(errno != 0 ? errno : ENOMEM);
      }
    }

    if (Mapping->GuestBase >= SyscallHandler::TASK_MAX_64BIT || Mapping->Length > SyscallHandler::TASK_MAX_64BIT - Mapping->GuestBase) {
      return ErrorResult(ENOMEM);
    }
    if (GuestAddressLimit != 0 && (Mapping->GuestBase >= GuestAddressLimit || Mapping->Length > GuestAddressLimit - Mapping->GuestBase)) {
      return ErrorResult(ENOMEM);
    }

    if (WritableAuxiliarySelected) {
      struct stat CurrentFileStatus {};
      errno = 0;
      if (::fstat(FD, &CurrentFileStatus) != 0) {
        return ErrorResult(errno != 0 ? errno : EBADF);
      }
      if (!S_ISREG(CurrentFileStatus.st_mode) ||
          static_cast<std::uint64_t>(CurrentFileStatus.st_dev) != Auxiliary->ManagedFileIdentity->first ||
          static_cast<std::uint64_t>(CurrentFileStatus.st_ino) != Auxiliary->ManagedFileIdentity->second) {
        return ErrorResult(ESTALE);
      }
    }

    LateMetadata =
      Handler->TrackMmap(Thread, Mapping->GuestBase, Length, Protection, Flags, StableFD, static_cast<off_t>(Offset), CachedSection);
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    int PublishResult {};
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      PublishResult = AddressSpace->PublishMappingsLocked(std::move(Mapping->Prepared), RetiredSnapshot, MemoryGuard);
    }
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm file mapping lost its prepared address-space owner");
    }
  }

  // Releasing the previous snapshot may drop auxiliary backing leases and do
  // blocking IPC. Keep that work outside both the memory guard and VMA lock.
  RetiredSnapshot.reset();
  if (Shared) {
    WafexRefreshSharedMappingsAfterIpcRecv(Thread ? Thread->CurrentFrame : nullptr);
  }
  const bool SuppressInvalidate =
    Wafex::ShouldZygoteSuppressMapInvalidate() && (Protection & PROT_WRITE) == 0;
  if (!SuppressInvalidate) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, Mapping->GuestBase, Mapping->Length, PendingResourceDeletion);
  } else if (PendingResourceDeletion) {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    Handler->VMATracking.FlushPendingResourceDeletions();
  }
  if (LateMetadata) {
    auto InvalidationLock = FEXCore::GuardSignalDeferringSectionWithFallback(ContextImpl->GetCodeInvalidationMutex(), Thread);
    ContextImpl->AddForceTSOInformation(LateMetadata->VolatileValidRanges, std::move(LateMetadata->VolatileInstructions));
  }
  return Mapping->GuestBase;
}
} // namespace FEX::HLE
