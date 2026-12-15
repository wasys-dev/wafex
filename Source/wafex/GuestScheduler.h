// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedGetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedSetparam(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedSetscheduler(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::int32_t Policy, std::uint64_t GuestParam);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedRRGetInterval(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSchedRRGetInterval32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestInterval);
