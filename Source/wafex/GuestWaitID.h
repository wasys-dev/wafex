// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestWaitID64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which,
                                                                        std::int32_t PID, std::uint64_t GuestInfo,
                                                                        std::int32_t Options, std::uint64_t GuestRusage);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestWaitID32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which,
                                                                        std::int32_t PID, std::uint64_t GuestInfo,
                                                                        std::int32_t Options, std::uint64_t GuestRusage);
