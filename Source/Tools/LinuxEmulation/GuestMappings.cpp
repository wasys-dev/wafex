// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMappings.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <array>
#include <cerrno>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace FEX::HLE {
int WafexPrepareGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking,
                                FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings& Prepared) noexcept {
  if (Context == nullptr) {
    return -EINVAL;
  }

  try {
    using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
    constexpr std::size_t kStackMappings = 64;
    std::array<Mapping, kStackMappings> StackMappings {};
    std::vector<Mapping> HeapMappings;
    std::span<Mapping> Mappings;
    const std::size_t Count = VMATracking.VMAs.size();
    if (Count <= StackMappings.size()) {
      Mappings = std::span<Mapping>(StackMappings.data(), Count);
    } else {
      HeapMappings.resize(Count);
      Mappings = HeapMappings;
    }

    std::size_t Index = 0;
    for (const auto& [Base, VMA] : VMATracking.VMAs) {
      if (VMA.Base != Base || VMA.Length > std::numeric_limits<uint64_t>::max() - Base) {
        return -EINVAL;
      }

      const uint32_t Protection = (VMA.Prot.Readable ? FEXCore::CPU::WasmGuestAddressSpace::Read : 0) |
                                  (VMA.Prot.Writable ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0) |
                                  (VMA.Prot.Executable ? FEXCore::CPU::WasmGuestAddressSpace::Execute : 0);
      Mappings[Index++] = {Base, VMA.Length, Protection};
    }

    auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
    return ContextImpl->GetWasmAddressSpace().PrepareMappings(Mappings, Prepared);
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int WafexPublishGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking) noexcept {
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  const int PrepareResult = WafexPrepareGuestMappings(Context, VMATracking, Prepared);
  if (PrepareResult != 0) {
    return PrepareResult;
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  return ContextImpl->GetWasmAddressSpace().PublishMappings(std::move(Prepared));
}
} // namespace FEX::HLE
