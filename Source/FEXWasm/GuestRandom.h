// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestGetrandom(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, uint64_t Length,
                                                                 uint32_t Flags);
