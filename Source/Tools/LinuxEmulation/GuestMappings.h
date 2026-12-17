// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"

namespace FEXCore::Context {
class Context;
}

namespace FEX::HLE::VMATracking {
struct VMATracking;
}

namespace FEX::HLE {
// Caller must hold VMATracking.Mutex shared or exclusively. For a mapping
// transaction, hold it exclusively across prepare, host operation, and publish.
// This function does not acquire the source lock and prepares the complete
// permissions snapshot without publishing it.
int WafexPrepareGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking,
                                FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings& Prepared) noexcept;

// Caller must hold VMATracking.Mutex shared or exclusively. This function does
// not acquire the source lock and publishes the entire permissions snapshot at once.
int WafexPublishGuestMappings(FEXCore::Context::Context* Context, const VMATracking::VMATracking& VMATracking) noexcept;
} // namespace FEX::HLE
