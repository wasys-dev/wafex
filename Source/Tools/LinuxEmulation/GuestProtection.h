// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <cstdint>

namespace FEXCore::Context {
class Context;
}

namespace FEX::HLE {
// Caller serializes the VMA layout and publishes the returned full snapshot
// after updating the matching guest VMA metadata. A zero length is a no-op:
// it returns success without changing Prepared, so the caller must not publish
// for that request.
int WafexPrepareGuestProtection(FEXCore::Context::Context* Context, uint64_t Address, uint64_t Length, uint32_t Protection,
                                  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings& Prepared) noexcept;
} // namespace FEX::HLE
