// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#include "Tools/LinuxEmulation/FixedELFLoader.h"

#include "Tools/LinuxEmulation/FixedELFImage.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <cerrno>
#include <cstdint>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
  [[nodiscard]] uint32_t GuestProtectionToVMA(uint32_t Protection) {
    int LinuxProtection = 0;
    if ((Protection & FEXCore::CPU::WasmGuestAddressSpace::Read) != 0) {
      LinuxProtection |= PROT_READ;
    }
    if ((Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0) {
      LinuxProtection |= PROT_WRITE;
    }
    if ((Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0) {
      LinuxProtection |= PROT_EXEC;
    }
    return static_cast<uint32_t>(LinuxProtection);
  }

  [[nodiscard]] int ErrnoFromPrepareResult(int Result) {
    if (Result == 0) {
      return 0;
    }
    return Result < 0 && Result != std::numeric_limits<int>::min() ? -Result : EIO;
  }
} // namespace

std::optional<uintptr_t> InstallWasmFixedELFImage(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                                  FEXCore::Core::InternalThreadState* Thread, int FD, std::span<const Elf64_Phdr> Headers,
                                                  size_t BrkReserve, std::uint64_t LoadBias, bool RejectOverlap) {
  if (Context == nullptr || Handler == nullptr || Thread == nullptr) {
    errno = EINVAL;
    return {};
  }

  auto Image = PrepareWasmFixedELFImage(FD, Headers, BrkReserve, LoadBias);
  if (!Image) {
    if (errno == 0) {
      errno = EINVAL;
    }
    return {};
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace {};
  try {
    AddressSpace = &ContextImpl->GetWasmAddressSpace();
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  }

  for (const auto& Mapping : Image->Mappings) {
    if (Mapping.Base > std::numeric_limits<uintptr_t>::max() || Mapping.Length > std::numeric_limits<uintptr_t>::max() ||
        Mapping.Length > std::numeric_limits<uintptr_t>::max() - Mapping.Base) {
      errno = EOVERFLOW;
      return {};
    }
  }

  std::uint64_t EnvelopeBase = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t EnvelopeEnd = 0;
  if (RejectOverlap) {
    for (const auto& Mapping : Image->Mappings) {
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        errno = EOVERFLOW;
        return {};
      }
      EnvelopeBase = std::min(EnvelopeBase, Mapping.Base);
      EnvelopeEnd = std::max(EnvelopeEnd, Mapping.Base + Mapping.Length);
    }
    if (EnvelopeBase == std::numeric_limits<std::uint64_t>::max() || EnvelopeEnd <= EnvelopeBase) {
      errno = EINVAL;
      return {};
    }
  }

  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  bool PendingResourceDeletion {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);

    if (RejectOverlap) {
      std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> ExistingMappings;
      const int CaptureResult = AddressSpace->CaptureMappings(ExistingMappings);
      if (CaptureResult != 0) {
        errno = ErrnoFromPrepareResult(CaptureResult);
        return {};
      }

      for (const auto& Existing : ExistingMappings) {
        if (Existing.Length > std::numeric_limits<std::uint64_t>::max() - Existing.Base) {
          errno = EOVERFLOW;
          return {};
        }
        const std::uint64_t ExistingEnd = Existing.Base + Existing.Length;
        if (Existing.Base < EnvelopeEnd && EnvelopeBase < ExistingEnd) {
          errno = EEXIST;
          return {};
        }
      }

      for (const auto& [Base, VMA] : Handler->VMATracking.VMAs) {
        if (VMA.Base != Base || VMA.Length > std::numeric_limits<std::uint64_t>::max() - VMA.Base) {
          errno = EOVERFLOW;
          return {};
        }
        const std::uint64_t ExistingEnd = VMA.Base + VMA.Length;
        if (VMA.Base < EnvelopeEnd && EnvelopeBase < ExistingEnd) {
          errno = EEXIST;
          return {};
        }
      }
    }

    const int PrepareResult = AddressSpace->PrepareCurrentOverlays(Image->Mappings, true, Prepared);
    if (PrepareResult != 0) {
      errno = ErrnoFromPrepareResult(PrepareResult);
      return {};
    }

    const auto Flags = VMATracking::VMAFlags::fromFlags(MAP_ANONYMOUS | MAP_PRIVATE);
    for (const auto& Mapping : Image->Mappings) {
      const int Protection = static_cast<int>(GuestProtectionToVMA(Mapping.Protection));
      Handler->VMATracking.TrackVMARange(Context, nullptr, static_cast<uintptr_t>(Mapping.Base), 0, static_cast<uintptr_t>(Mapping.Length),
                                         Flags, VMATracking::VMAProt::fromProt(Protection));
    }

    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    const int PublishResult = AddressSpace->PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm fixed ELF mapping snapshot publish violated its prepared-owner contract: {}", PublishResult);
    }
  }

  for (size_t Index = 0; Index < Image->Mappings.size(); ++Index) {
    const auto& Mapping = Image->Mappings[Index];
    const bool FlushPendingResources = PendingResourceDeletion && Index + 1 == Image->Mappings.size();
    const bool SuppressInvalidate =
      Wafex::ShouldZygoteSuppressMapInvalidate() &&
      (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) == 0;
    if (!SuppressInvalidate) {
      Handler->InvalidateCodeRangeIfNecessary(Thread, Mapping.Base, Mapping.Length, FlushPendingResources);
    } else if (FlushPendingResources) {
      auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
      Handler->VMATracking.FlushPendingResourceDeletions();
    }
  }

  return Image->BrkBase;
}
} // namespace FEX::HLE
