// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockAdjtime64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAdjtimex64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockAdjtime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAdjtimex32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex);
