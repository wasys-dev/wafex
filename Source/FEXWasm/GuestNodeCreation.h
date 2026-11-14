// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMknodat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                      std::uint32_t Mode, std::uint32_t Device);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMknod64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint32_t Mode,
                    std::uint32_t Device);
