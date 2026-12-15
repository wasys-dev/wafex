// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestShmctl64(FEXCore::Core::CpuStateFrame* Frame,
                                                                      std::int32_t ShmID,
                                                                      std::int32_t Command,
                                                                      std::uint64_t GuestBuffer);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestShmctl32(FEXCore::Core::CpuStateFrame* Frame,
                                                                      std::int32_t ShmID,
                                                                      std::int32_t GuestCommand,
                                                                      std::uint32_t GuestBuffer);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestShmctlDirect32(FEXCore::Core::CpuStateFrame* Frame,
                                                                            std::int32_t ShmID,
                                                                            std::int32_t Command,
                                                                            std::uint32_t GuestBuffer);
