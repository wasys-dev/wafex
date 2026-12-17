// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPrlimit64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint32_t Resource, std::uint64_t GuestNewRlimit, std::uint64_t GuestOldRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetrusage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRusage32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint32_t GuestOutput);
