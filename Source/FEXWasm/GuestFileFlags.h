// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Adapts x86-64 FS_IOC_{GET,SET}FLAGS, FS_IOC_{GET,SET}VERSION,
// FS_IOC_FS{GET,SET}XATTR, and FS_IOC_{GET,SET}FSLABEL using owned host buffers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFileFlags64(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                        std::uint32_t Command, std::uint64_t GuestArgument);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFileFlags32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                        std::uint32_t Command, std::uint32_t GuestArgument);
