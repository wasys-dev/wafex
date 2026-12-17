// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Tools/LinuxEmulation/GuestStackGrowth.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/resource.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestStackMinimumAddress = 0x1'0000;
// Linux 7.1 defaults stack_guard_gap to 256 guest pages. A custom kernel
// boot-time stack_guard_gap value is not exposed through this runtime.
constexpr std::uint64_t GuestStackGuardGap = 256 * GuestPageSize;
} // namespace

bool WasmTryGrowGuestStack(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler,
                           FEXCore::Core::InternalThreadState* Thread, std::uint64_t FaultAddress,
                           std::uint16_t FaultErrorCode) noexcept {
  if (Frame == nullptr || Handler == nullptr || Thread == nullptr || Frame->WasmAddressSpace == nullptr ||
      (FaultErrorCode & FEXCore::X86State::X86_PF_PROT) != 0) {
    return false;
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  std::uint64_t InvalidateBase {};
  std::uint64_t InvalidateLength {};
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    auto& VMAs = Handler->VMATracking.VMAs;
    auto StackIt = VMAs.upper_bound(FaultAddress);
    if (StackIt == VMAs.end()) {
      return false;
    }

    auto& Stack = StackIt->second;
    if (!Stack.Flags.GrowDown || Stack.Flags.Shared || Stack.Resource != nullptr || Stack.Base != StackIt->first ||
        FaultAddress >= Stack.Base || Stack.Length > std::numeric_limits<std::uint64_t>::max() - Stack.Base) {
      return false;
    }

    const std::uint64_t NewBase = FaultAddress & ~(GuestPageSize - 1);
    if (NewBase >= Stack.Base || NewBase < GuestStackMinimumAddress) {
      return false;
    }

    if (StackIt != VMAs.begin()) {
      const auto Previous = std::prev(StackIt);
      if (Previous->second.Length > std::numeric_limits<std::uint64_t>::max() - Previous->second.Base) {
        return false;
      }
      const std::uint64_t PreviousEnd = Previous->second.Base + Previous->second.Length;
      const auto& PreviousVMA = Previous->second;
      const bool PreviousAccessible = PreviousVMA.Prot.Readable || PreviousVMA.Prot.Writable || PreviousVMA.Prot.Executable;
      if (PreviousEnd > NewBase ||
          (!PreviousVMA.Flags.GrowDown && PreviousAccessible && NewBase - PreviousEnd < GuestStackGuardGap)) {
        return false;
      }
    }

    const std::uint32_t Protection = (Stack.Prot.Readable ? FEXCore::CPU::WasmGuestAddressSpace::Read : 0) |
                                    (Stack.Prot.Writable ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0) |
                                    (Stack.Prot.Executable ? FEXCore::CPU::WasmGuestAddressSpace::Execute : 0);
    const std::uint32_t RequiredProtection = (FaultErrorCode & FEXCore::X86State::X86_PF_INSTR) != 0
                                               ? FEXCore::CPU::WasmGuestAddressSpace::Execute
                                               : (FaultErrorCode & FEXCore::X86State::X86_PF_WRITE) != 0
                                                   ? FEXCore::CPU::WasmGuestAddressSpace::Write
                                                   : FEXCore::CPU::WasmGuestAddressSpace::Read;
    if (!FEXCore::CPU::WasmGuestAddressSpace::HasEffectiveProtection(Protection, RequiredProtection)) {
      return false;
    }

    const std::uint64_t GrowthLength = Stack.Base - NewBase;
    const std::uint64_t StackEnd = Stack.Base + Stack.Length;
    const std::uint64_t NewStackSize = StackEnd - NewBase;

    // Match expand_downwards()/acct_stack_growth(): address-space accounting
    // charges only the newly-grown pages, while RLIMIT_AS applies to all
    // guest VMAs tracked by this software address space. The host Wasm
    // backing allocations are not the guest virtual address-space size.
    std::uint64_t TotalMappedLength {};
    for (const auto& Entry : VMAs) {
      const auto& VMA = Entry.second;
      if (VMA.Length > std::numeric_limits<std::uint64_t>::max() - TotalMappedLength) {
        return false;
      }
      TotalMappedLength += VMA.Length;
    }
    if (GrowthLength > std::numeric_limits<std::uint64_t>::max() - TotalMappedLength) {
      return false;
    }
    struct rlimit AddressSpaceLimit {};
    if (::getrlimit(RLIMIT_AS, &AddressSpaceLimit) != 0 ||
        (AddressSpaceLimit.rlim_cur != RLIM_INFINITY &&
         TotalMappedLength + GrowthLength > AddressSpaceLimit.rlim_cur)) {
      return false;
    }

    struct rlimit StackLimit {};
    if (::getrlimit(RLIMIT_STACK, &StackLimit) != 0 ||
        (StackLimit.rlim_cur != RLIM_INFINITY && NewStackSize > StackLimit.rlim_cur)) {
      return false;
    }

    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
    bool PermissionsEnabled {};
    if (AddressSpace->CaptureMappings(CurrentMappings, &PermissionsEnabled) != 0 || !PermissionsEnabled) {
      return false;
    }

    std::optional<std::uint32_t> MaximumProtection;
    bool WipeOnFork {};
    bool DontFork {};
    for (const auto& Mapping : CurrentMappings) {
      if (Stack.Base >= Mapping.Base && Stack.Base - Mapping.Base < Mapping.Length) {
        if (!Mapping.GrowDown || Mapping.Shared || Mapping.BusError || Mapping.FileSource || Mapping.Protection != Protection) {
          return false;
        }
        MaximumProtection = Mapping.MaximumProtection;
        WipeOnFork = Mapping.WipeOnFork;
        DontFork = Mapping.DontFork;
        break;
      }
    }
    if (!MaximumProtection) {
      return false;
    }

    auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(GrowthLength);
    if (!Backing) {
      return false;
    }

    FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
    const std::shared_ptr<void> BackingOwner {Backing};
    const int PrepareResult = AddressSpace->PrepareMapBacking(NewBase, Backing->HostBase(), GrowthLength, Protection, false, Prepared,
                                                               BackingOwner, *MaximumProtection, false, true, {}, 0, WipeOnFork, DontFork);
    if (PrepareResult != 0) {
      return false;
    }

    auto Expanded = Stack;
    Expanded.Base = NewBase;
    // VMAEntry::Offset is a byte file offset, unlike Linux vm_pgoff. This
    // mapping is anonymous, so preserve its existing zero offset rather than
    // subtracting from zero or storing a page-based address in a byte field.
    Expanded.Length = NewStackSize;
    try {
      const auto [NewIt, Inserted] = VMAs.emplace(NewBase, Expanded);
      if (!Inserted) {
        return false;
      }
      static_cast<void>(NewIt);
    } catch (const std::bad_alloc&) {
      return false;
    } catch (const std::length_error&) {
      return false;
    }
    VMAs.erase(StackIt);

    const int PublishResult = AddressSpace->PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm stack growth lost its prepared address-space owner");
    }
    InvalidateBase = NewBase;
    InvalidateLength = GrowthLength;
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, InvalidateBase, InvalidateLength, false);
  return true;
}

bool WasmTryGrowGuestStackForCopy(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t FaultAddress,
                                 bool IsWrite) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->Thread->CurrentFrame != Frame ||
      Frame->Thread->CTX == nullptr || _SyscallHandler == nullptr) {
    return false;
  }
  const auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Frame->Thread->CTX);
  if (Context->SyscallHandler != _SyscallHandler) {
    return false;
  }

  const std::uint16_t FaultErrorCode = FEXCore::X86State::X86_PF_USER |
                                       (IsWrite ? FEXCore::X86State::X86_PF_WRITE : 0);
  return WasmTryGrowGuestStack(Frame, _SyscallHandler, Frame->Thread, FaultAddress, FaultErrorCode);
}
#endif
} // namespace FEX::HLE
