// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestProtection.h"

#include "Interface/Context/Context.h"

#include <cerrno>
#include <cstdint>
#include <limits>
#include <sys/mman.h>

namespace FEX::HLE {
int WafexPrepareGuestProtection(FEXCore::Context::Context* Context, uint64_t Address, uint64_t Length, uint32_t Protection,
                                  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings& Prepared) noexcept {
  constexpr uint64_t PageSize = 4096;
  constexpr uint64_t PageMask = PageSize - 1;
  constexpr uint32_t ValidProtection = PROT_READ | PROT_WRITE | PROT_EXEC;

  if ((Address & PageMask) != 0 || (Protection & ~ValidProtection) != 0) {
    return -EINVAL;
  }
  if (Length == 0) {
    return 0;
  }
  if (Context == nullptr || Length > std::numeric_limits<uint64_t>::max() - PageMask) {
    return -EINVAL;
  }

  const uint64_t RoundedLength = (Length + PageMask) & ~PageMask;
  if (RoundedLength > std::numeric_limits<uint64_t>::max() - Address) {
    return -EINVAL;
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
  return ContextImpl->GetWasmAddressSpace().PrepareProtect(Address, RoundedLength, AddressSpaceProtection, Prepared);
}
} // namespace FEX::HLE
