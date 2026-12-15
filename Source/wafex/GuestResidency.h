// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Implements x86-64 mincore over the guest software-mapping snapshot.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMincore64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length,
                      std::uint64_t VectorAddress);
