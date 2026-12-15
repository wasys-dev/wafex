// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedSetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID, std::uint64_t GuestAttr, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSchedGetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID,
                                                                            std::uint64_t GuestAttr, std::uint32_t Size,
                                                                            std::uint32_t Flags);
