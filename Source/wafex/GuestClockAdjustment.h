// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockAdjtime64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestAdjtimex64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestClockAdjtime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestAdjtimex32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex);
