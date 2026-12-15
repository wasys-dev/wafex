// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestModifyLDT32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Func,
                                                                          std::uint32_t GuestBuffer,
                                                                          std::uint32_t ByteCount) noexcept;
