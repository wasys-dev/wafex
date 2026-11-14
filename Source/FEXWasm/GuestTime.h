// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGetres(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockGetres32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Clock, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGettimeofday(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Tv, std::uint64_t Timezone);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGettimeofday32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Tv, std::uint64_t Timezone);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTime(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTime32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Output);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTimes32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTms);
