// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSigaltstack(FEXCore::Core::CpuStateFrame* Frame, uint64_t NewSS, uint64_t OldSS,
                                                                   uint32_t GuestWordBits) noexcept;
