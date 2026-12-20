// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#include "Tools/LinuxEmulation/AnonymousMapping.h"
#include "Tools/LinuxEmulation/SoftwareMappings.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr uint32_t LinuxMapTypeMask = 0x0f;
  constexpr uint32_t LinuxMapSharedValidate = 0x03;
  constexpr uint32_t LinuxMapFixedNoReplace = 0x100000;
  constexpr uint32_t LinuxMapNoReserve = 0x4000;
  constexpr uint32_t LinuxMapPopulate = 0x8000;
  constexpr uint32_t LinuxMapNonBlock = 0x10000;
  constexpr uint32_t LinuxMapStack = 0x20000;
  constexpr uint32_t LinuxMapDenyWrite = 0x800;
  constexpr uint32_t LinuxMapExecutable = 0x1000;
  constexpr uint32_t LinuxMapLocked = 0x2000;
  constexpr uint32_t LinuxMapGrowDown = 0x100;
  constexpr uint32_t LinuxMapHugeTLB = 0x40000;
  constexpr uint32_t LinuxMapSync = 0x80000;
  constexpr uint64_t GuestPageSize = 4096;

  std::uint64_t ErrorResult(int Error) {
    return static_cast<std::uint64_t>(-Error);
  }
} // namespace

std::uint64_t WasmMapGuestAnonymous(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                    std::uint64_t Address, std::uint64_t Length, int Protection, int Flags, std::uint64_t GuestAddressLimit) {
  if (Context == nullptr || Handler == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (Length == 0) {
    return ErrorResult(EINVAL);
  }

  const uint32_t MapFlags = static_cast<uint32_t>(Flags);
  const uint32_t MapType = MapFlags & LinuxMapTypeMask;
  if (MapType == LinuxMapSharedValidate) {
    return ErrorResult(EINVAL);
  }
  const bool Shared = MapType == static_cast<uint32_t>(MAP_SHARED);
  const bool GrowDown = (MapFlags & LinuxMapGrowDown) != 0;
  if ((MapType != static_cast<uint32_t>(MAP_PRIVATE) && !Shared) || (MapFlags & MAP_ANONYMOUS) == 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (GrowDown && Shared) {
    return ErrorResult(EOPNOTSUPP);
  }

  if ((MapFlags & LinuxMapLocked) != 0 || (MapFlags & LinuxMapHugeTLB) != 0 || (MapFlags & LinuxMapSync) != 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  constexpr uint32_t IgnoredHintFlags =
    LinuxMapNoReserve | LinuxMapPopulate | LinuxMapNonBlock | LinuxMapStack | LinuxMapDenyWrite | LinuxMapExecutable;
  constexpr uint32_t SupportedFlags =
    LinuxMapTypeMask | MAP_ANONYMOUS | MAP_FIXED | LinuxMapFixedNoReplace | X86_64_MAP_32BIT | LinuxMapGrowDown | IgnoredHintFlags;
  const uint32_t UnknownFlags = MapFlags & ~SupportedFlags;
  // Linux keeps ignoring unknown flag bits for MAP_SHARED compatibility,
  // while MAP_SHARED_VALIDATE exists specifically to reject them.
  if (UnknownFlags != 0 && MapType != static_cast<uint32_t>(MAP_SHARED)) {
    return ErrorResult(EOPNOTSUPP);
  }

  const bool Fixed = (MapFlags & MAP_FIXED) != 0;
  const bool NoReplace = (MapFlags & LinuxMapFixedNoReplace) != 0;
  // Fixed mappings retain their requested address, including when callers
  // combine MAP_32BIT with MAP_FIXED or MAP_FIXED_NOREPLACE.
  const bool NeedsGuestPlacement = !Fixed && !NoReplace;
  // Keep default top-down anonymous placement within the 47-bit x86-64 user
  // address range so Wine 64-bit / win32u / glibc never receive bit-47-set pointers.
  constexpr std::uint64_t DefaultAnonymousPlacementLimit = (1ULL << 47) - GuestPageSize;
  const std::uint64_t PlacementAddressLimit =
    NeedsGuestPlacement && GuestAddressLimit == 0 ? DefaultAnonymousPlacementLimit : GuestAddressLimit;

  if (Length > std::numeric_limits<uint64_t>::max() - (GuestPageSize - 1)) {
    return ErrorResult(ENOMEM);
  }
  const uint64_t RoundedLength = (Length + GuestPageSize - 1) & ~(GuestPageSize - 1);
  if (Fixed || NoReplace) {
    if (Address >= SyscallHandler::TASK_MAX_64BIT || RoundedLength > SyscallHandler::TASK_MAX_64BIT - Address) {
      return ErrorResult(ENOMEM);
    }
  }

  if ((Protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0) {
    return ErrorResult(EINVAL);
  }
  uint32_t AddressSpaceProtection {};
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

  std::optional<WasmAnonymousMapping> Mapping;
  std::optional<SyscallHandler::LateApplyExtendedVolatileMetadata> LateMetadata;
  std::optional<FEXCore::ExecutableFileSectionInfo> CachedSection;
  bool PendingResourceDeletion {};
  int PublishResult {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    thread_local std::vector<std::pair<std::uint64_t, std::uint64_t>> ExistingVMARanges;
    ExistingVMARanges.clear();
    if (NeedsGuestPlacement) {
      try {
        ExistingVMARanges.reserve(Handler->VMATracking.VMAs.size());
        for (const auto& [Base, VMA] : Handler->VMATracking.VMAs) {
          if (Base < PlacementAddressLimit) {
            ExistingVMARanges.emplace_back(Base, VMA.Length);
          }
        }
      } catch (const std::bad_alloc&) {
        return ErrorResult(ENOMEM);
      } catch (const std::length_error&) {
        return ErrorResult(ENOMEM);
      }
    }

    errno = 0;
    Mapping = PrepareWasmAnonymousMapping(*AddressSpace, Address, Length, AddressSpaceProtection, Fixed, NoReplace, Shared,
                                          PlacementAddressLimit, ExistingVMARanges,
                                          FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write |
                                            FEXCore::CPU::WasmGuestAddressSpace::Execute,
                                          GrowDown);
    if (!Mapping) {
      return ErrorResult(errno != 0 ? errno : ENOMEM);
    }

    if (Mapping->GuestBase >= SyscallHandler::TASK_MAX_64BIT || Mapping->Length > SyscallHandler::TASK_MAX_64BIT - Mapping->GuestBase) {
      return ErrorResult(ENOMEM);
    }
    if (GuestAddressLimit != 0 && (Mapping->GuestBase >= GuestAddressLimit || Mapping->Length > GuestAddressLimit - Mapping->GuestBase)) {
      return ErrorResult(ENOMEM);
    }

    LateMetadata = Handler->TrackMmap(Thread, Mapping->GuestBase, Length, Protection, Flags, -1, 0, CachedSection);
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    PublishResult = AddressSpace->PublishMappings(std::move(Mapping->Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm anonymous mapping lost its prepared address-space owner");
    }
  }

  const bool SuppressInvalidate =
    Wafex::ShouldZygoteSuppressMapInvalidate() && (Protection & PROT_WRITE) == 0;
  if (!SuppressInvalidate) {
    Handler->InvalidateCodeRangeIfNecessary(Thread, Mapping->GuestBase, Mapping->Length, PendingResourceDeletion);
  } else if (PendingResourceDeletion) {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    Handler->VMATracking.FlushPendingResourceDeletions();
  }
  // Anonymous mappings currently have no file-backed volatile metadata.
  if (LateMetadata) {
    auto InvalidationLock = FEXCore::GuardSignalDeferringSectionWithFallback(ContextImpl->GetCodeInvalidationMutex(), Thread);
    ContextImpl->AddForceTSOInformation(LateMetadata->VolatileValidRanges, std::move(LateMetadata->VolatileInstructions));
  }
  return Mapping->GuestBase;
}
} // namespace FEX::HLE
