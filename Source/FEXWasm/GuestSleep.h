// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNanosleep(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest, std::uint64_t GuestRemaining);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestClockNanosleep(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::int32_t Flags, std::uint64_t GuestRequest, std::uint64_t GuestRemaining);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNanosleep32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest, std::uint64_t GuestRemaining);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestClockNanosleep32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::int32_t Flags, std::uint64_t GuestRequest, std::uint64_t GuestRemaining);
