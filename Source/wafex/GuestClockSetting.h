// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockSettime64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t GuestTimespec);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t GuestTimespec);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSettimeofday64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimeval, std::uint64_t GuestTimezone);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSettimeofday32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimeval, std::uint64_t GuestTimezone);
