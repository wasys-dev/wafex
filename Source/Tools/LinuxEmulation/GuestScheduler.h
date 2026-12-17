// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedGetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedSetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedSetscheduler(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::int32_t Policy, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedRRGetInterval(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSchedRRGetInterval32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval);
