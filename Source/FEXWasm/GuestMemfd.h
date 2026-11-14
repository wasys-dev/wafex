// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMemfdCreate64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName, std::uint32_t Flags);
