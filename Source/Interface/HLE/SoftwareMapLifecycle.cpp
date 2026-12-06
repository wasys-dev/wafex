// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestProtection.h"
#include "FEXWasm/SoftwareMappings.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
// Linux UAPI mprotect growth modifiers are not exposed by every libc's
// <sys/mman.h>, so keep their stable UAPI values local to this adapter.
constexpr std::uint32_t LinuxProtGrowDown = 0x01000000;
constexpr std::uint32_t LinuxProtGrowUp = 0x02000000;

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
} // namespace

int EnableWasmGuestMappings(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                            FEXCore::Core::InternalThreadState* Thread) {
  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  const int Result = AddressSpace.PrepareCurrentOverlays({}, true, Prepared);
  return Result != 0 ? Result : AddressSpace.PublishMappings(std::move(Prepared));
}

std::uint64_t WasmInitializeGuestProtection(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                           FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address,
                                           std::uint64_t Length, int Protection) {
  constexpr std::uint32_t ValidProtection = PROT_READ | PROT_WRITE | PROT_EXEC;
  if (Context == nullptr || Handler == nullptr || (static_cast<std::uint32_t>(Protection) & ~ValidProtection) != 0) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t RoundedLength {};
  if (!RoundGuestLength(Length, RoundedLength) || RoundedLength > std::numeric_limits<std::uint64_t>::max() - Address) {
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
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  bool PermissionsEnabled {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      PermissionsEnabled = AddressSpace.PermissionsEnabledLocked(MemoryGuard);
    }

    if (!PermissionsEnabled) {
      const int PrepareResult = AddressSpace.PrepareBootstrapProtect(Address, RoundedLength, AddressSpaceProtection, Prepared);
      if (PrepareResult == -EOPNOTSUPP) {
        FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
        PermissionsEnabled = AddressSpace.PermissionsEnabledLocked(MemoryGuard);
        if (!PermissionsEnabled) {
          return static_cast<std::uint64_t>(PrepareResult);
        }
      } else if (PrepareResult != 0) {
        return static_cast<std::uint64_t>(PrepareResult);
      }
    }

    if (!PermissionsEnabled) {
      Handler->TrackMprotect(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), RoundedLength, Protection);
      const int PublishResult = AddressSpace.PublishMappings(std::move(Prepared));
      if (PublishResult != 0) {
        ERROR_AND_DIE_FMT("Wasm bootstrap protection lost its prepared address-space owner");
      }
    }
  }

  if (PermissionsEnabled) {
    return WasmProtectGuestMemory(Context, Handler, Thread, Address, Length, Protection);
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, Address, RoundedLength, false);
  return 0;
}

void WasmTrackGuestVirtualPage(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                               FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address,
                               std::uint64_t Length, int Protection) {
  if (Context == nullptr || Handler == nullptr) {
    return;
  }
  static_assert(FEXCore::CPU::WasmGuestAddressSpace::Read == PROT_READ);
  static_assert(FEXCore::CPU::WasmGuestAddressSpace::Write == PROT_WRITE);
  static_assert(FEXCore::CPU::WasmGuestAddressSpace::Execute == PROT_EXEC);
  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
  // FEX registers the x86-64 vsyscall trap page as metadata without allocating
  // instruction backing. Its execution adapter remains a separate capability.
  if (Address != 0xffffffffff600000ULL || Length != GuestPageSize) {
    const int Result = AddressSpace.Protect(Address, Length, static_cast<uint32_t>(Protection));
    if (Result != 0) {
      ERROR_AND_DIE_FMT("Wasm loader could not track its guest mapping permissions");
    }
  }
  Handler->VMATracking.TrackVMARange(Context, nullptr, Address, 0, Length,
                                    VMATracking::VMAFlags::fromFlags(MAP_ANONYMOUS | MAP_PRIVATE),
                                    VMATracking::VMAProt::fromProt(Protection));
}

std::uint64_t WasmUnmapGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                  FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address,
                                  std::uint64_t Length) {
  if ((Address & GuestPageMask) != 0) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t RoundedLength {};
  if (!RoundGuestLength(Length, RoundedLength) || RoundedLength > std::numeric_limits<std::uint64_t>::max() - Address) {
    return ErrorResult(EINVAL);
  }
  if (Context == nullptr || Handler == nullptr) {
    return ErrorResult(EINVAL);
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  std::shared_ptr<const void> RetiredSnapshot;
  bool PendingResourceDeletion {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    const int PrepareResult = AddressSpace.PrepareUnmap(Address, RoundedLength, Prepared);
    if (PrepareResult != 0) {
      return static_cast<std::uint64_t>(PrepareResult);
    }

    Handler->TrackMunmap(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), RoundedLength);
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    int PublishResult {};
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      PublishResult = AddressSpace.PublishMappingsLocked(std::move(Prepared), RetiredSnapshot, MemoryGuard);
    }
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm unmap lost its prepared address-space owner");
    }
  }

  // Releasing the old snapshot may drop auxiliary backing leases and perform
  // blocking IPC. Do so after both the memory guard and VMA lock have left.
  RetiredSnapshot.reset();
  Handler->InvalidateCodeRangeIfNecessary(Thread, Address, RoundedLength, PendingResourceDeletion);
  return 0;
}

std::uint64_t WasmProtectGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                    FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address,
                                    std::uint64_t Length, int Protection) {
  using AddressSpaceType = FEXCore::CPU::WasmGuestAddressSpace;
  static_assert(AddressSpaceType::Read == PROT_READ);
  static_assert(AddressSpaceType::Write == PROT_WRITE);
  static_assert(AddressSpaceType::Execute == PROT_EXEC);
  const std::uint32_t InputProtection = static_cast<std::uint32_t>(Protection);
  constexpr std::uint32_t GrowthModifiers = LinuxProtGrowDown | LinuxProtGrowUp;
  const std::uint32_t GrowthMode = InputProtection & GrowthModifiers;

  if (GrowthMode == GrowthModifiers) {
    return ErrorResult(EINVAL);
  }
  if ((Address & GuestPageMask) != 0) {
    return ErrorResult(EINVAL);
  }
  if (Length == 0) {
    return 0;
  }

  if (Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
    return ErrorResult(ENOMEM);
  }
  const std::uint64_t RoundedLength = (Length + GuestPageMask) & ~GuestPageMask;
  if (RoundedLength == 0 || RoundedLength > std::numeric_limits<std::uint64_t>::max() - Address) {
    return ErrorResult(ENOMEM);
  }

  const std::uint32_t NormalizedProtection = InputProtection & ~GrowthModifiers;
  constexpr std::uint32_t ValidProtection = PROT_READ | PROT_WRITE | PROT_EXEC;
  if ((NormalizedProtection & ~ValidProtection) != 0 || Context == nullptr || Handler == nullptr) {
    return ErrorResult(EINVAL);
  }
  const std::uint64_t RequestedEnd = Address + RoundedLength;

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  AddressSpaceType::PreparedMappings Prepared;
  std::uint64_t ProtectAddress = Address;
  std::uint64_t ProtectLength {};
  int RangeResult {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    if (GrowthMode != 0) {
      auto Candidate = Handler->VMATracking.FindVMAEntry(Address);
      if (Candidate == Handler->VMATracking.VMAs.end()) {
        Candidate = Handler->VMATracking.VMAs.lower_bound(Address);
      }
      if (Candidate == Handler->VMATracking.VMAs.end() || Candidate->second.Base >= RequestedEnd) {
        return ErrorResult(ENOMEM);
      }

      if (GrowthMode == LinuxProtGrowDown) {
        if (!Candidate->second.Flags.GrowDown) {
          return ErrorResult(EINVAL);
        }
        ProtectAddress = Candidate->second.Base;
      } else {
        // No GROWSUP VMA is represented by this software address space yet.
        // Linux returns ENOMEM if no VMA overlaps the range, then EINVAL when
        // the matching VMA lacks VM_GROWSUP.
        return ErrorResult(EINVAL);
      }
    }

    // Linux changes VMAs in address order. A hole or a maximum-protection
    // violation stops the syscall, leaving the preceding changes in effect.
    // Plan that prefix before preparing its transactional snapshot so that a
    // failed allocation cannot be confused with an unmapped address.
    std::vector<AddressSpaceType::Mapping> Mappings;
    bool PermissionsEnabled {};
    if (const int CaptureResult = AddressSpace.CaptureMappings(Mappings, &PermissionsEnabled); CaptureResult != 0) {
      return static_cast<std::uint64_t>(CaptureResult);
    }
    if (!PermissionsEnabled) {
      return ErrorResult(EOPNOTSUPP);
    }

    std::uint64_t Cursor = ProtectAddress;
    for (const auto& Mapping : Mappings) {
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= Cursor) {
        continue;
      }
      if (Mapping.Base > Cursor) {
        break;
      }
      if ((NormalizedProtection & ~Mapping.MaximumProtection) != 0) {
        RangeResult = -EACCES;
        break;
      }
      Cursor = std::min(RequestedEnd, MappingEnd);
      if (Cursor == RequestedEnd) {
        break;
      }
    }
    if (Cursor != RequestedEnd && RangeResult == 0) {
      RangeResult = -ENOMEM;
    }
    ProtectLength = Cursor - ProtectAddress;
    if (ProtectLength == 0) {
      return static_cast<std::uint64_t>(RangeResult);
    }

    const int PrepareResult =
      FEXWasmPrepareGuestProtection(Context, ProtectAddress, ProtectLength, NormalizedProtection, Prepared);
    if (PrepareResult != 0) {
      return static_cast<std::uint64_t>(PrepareResult);
    }

    Handler->TrackMprotect(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ProtectAddress)), ProtectLength,
                           static_cast<int>(NormalizedProtection));
    const int PublishResult = AddressSpace.PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm protection change lost its prepared address-space owner");
    }
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, ProtectAddress, ProtectLength, false);
  return static_cast<std::uint64_t>(RangeResult);
}
} // namespace FEX::HLE
