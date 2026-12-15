// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSemctl64(FEXCore::Core::CpuStateFrame* Frame,
                                                                        std::int32_t SemaphoreID, std::int32_t SemaphoreNumber,
                                                                        std::int32_t Command, std::uint64_t Argument);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSemctlLegacy32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t SemaphoreID,
                                                                              std::int32_t SemaphoreNumber,
                                                                              std::int32_t Command,
                                                                              std::uint32_t ArgumentCell);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSemctlDirect32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t SemaphoreID,
                                                                              std::int32_t SemaphoreNumber,
                                                                              std::int32_t Command,
                                                                              std::uint32_t Argument);
