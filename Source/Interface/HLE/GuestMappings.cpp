// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMappings.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include "FEXWasm/GuestAddressSpace.h"

#include <cerrno>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace FEX::HLE {
int FEXWasmPrepareGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking,
                                FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings& Prepared) noexcept {
  if (Context == nullptr) {
    return -EINVAL;
  }

  try {
    using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;
    std::vector<Mapping> Mappings;
    Mappings.reserve(VMATracking.VMAs.size());

    for (const auto& [Base, VMA] : VMATracking.VMAs) {
      if (VMA.Base != Base) {
        return -EINVAL;
      }

      const uint32_t Protection = (VMA.Prot.Readable ? FEXCore::CPU::WasmGuestAddressSpace::Read : 0) |
                                  (VMA.Prot.Writable ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0) |
                                  (VMA.Prot.Executable ? FEXCore::CPU::WasmGuestAddressSpace::Execute : 0);
      Mappings.push_back({Base, VMA.Length, Protection});
    }

    auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
    return ContextImpl->GetWasmAddressSpace().PrepareMappings(Mappings, Prepared);
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

int FEXWasmPublishGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking) noexcept {
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  const int PrepareResult = FEXWasmPrepareGuestMappings(Context, VMATracking, Prepared);
  if (PrepareResult != 0) {
    return PrepareResult;
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  return ContextImpl->GetWasmAddressSpace().PublishMappings(std::move(Prepared));
}
} // namespace FEX::HLE
