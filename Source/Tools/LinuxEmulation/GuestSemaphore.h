// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSemop64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID, std::uint64_t GuestOperations, std::uint64_t OperationCount);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSemtimedop64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID,
                                                                         std::uint64_t GuestOperations, std::uint64_t OperationCount,
                                                                         std::uint64_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSemtimedop32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID,
                                                                         std::uint64_t GuestOperations, std::uint64_t OperationCount,
                                                                         std::uint64_t GuestTimeout);
