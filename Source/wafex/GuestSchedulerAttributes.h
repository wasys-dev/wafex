// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedSetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID, std::uint64_t GuestAttr, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSchedGetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID,
                                                                            std::uint64_t GuestAttr, std::uint32_t Size,
                                                                            std::uint32_t Flags);
