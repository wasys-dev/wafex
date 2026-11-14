// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestOldGetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSetrlimit(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint64_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSetRlimit32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Resource, std::uint32_t GuestRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPrlimit64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint32_t Resource, std::uint64_t GuestNewRlimit, std::uint64_t GuestOldRlimit);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetrusage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetRusage32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Who, std::uint32_t GuestOutput);
