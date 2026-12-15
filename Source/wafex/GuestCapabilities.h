// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestCapget64(FEXCore::Core::CpuStateFrame* Frame,
                                                                       std::uint64_t GuestHeader, std::uint64_t GuestData);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestCapset64(FEXCore::Core::CpuStateFrame* Frame,
                                                                       std::uint64_t GuestHeader, std::uint64_t GuestData);
