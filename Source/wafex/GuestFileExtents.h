// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestFiemap64(FEXCore::Core::CpuStateFrame* Frame,
                                                                       std::uint32_t FD,
                                                                       std::uint32_t Command,
                                                                       std::uint64_t GuestArgument);

// Adapts the x86-64 FIBMAP and FIGETBSZ ioctls using owned 32-bit buffers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestFileBlockInfo64(FEXCore::Core::CpuStateFrame* Frame,
                                                                               std::uint32_t FD,
                                                                               std::uint32_t Command,
                                                                               std::uint64_t GuestArgument);
