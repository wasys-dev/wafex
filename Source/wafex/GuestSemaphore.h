// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSemop64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID, std::uint64_t GuestOperations, std::uint64_t OperationCount);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSemtimedop64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID,
                                                                         std::uint64_t GuestOperations, std::uint64_t OperationCount,
                                                                         std::uint64_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSemtimedop32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemID,
                                                                         std::uint64_t GuestOperations, std::uint64_t OperationCount,
                                                                         std::uint64_t GuestTimeout);
