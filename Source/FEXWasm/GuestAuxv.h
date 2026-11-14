// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestGetAuxv64(FEXCore::Core::CpuStateFrame* Frame,
                                                                         std::uint64_t GuestTarget,
                                                                         std::uint64_t UserSize,
                                                                         std::uint64_t Arg4,
                                                                         std::uint64_t Arg5);
