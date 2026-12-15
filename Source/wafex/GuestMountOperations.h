// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestFsconfig64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                       std::uint32_t Command, std::uint64_t GuestKey,
                                                                       std::uint64_t GuestValue, std::int32_t Auxiliary);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMoveMount64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FromDirectoryFD,
                                                                        std::uint64_t GuestFromPath, std::int32_t ToDirectoryFD,
                                                                        std::uint64_t GuestToPath, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMountSetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD,
                                                                           std::uint64_t GuestPath, std::uint32_t Flags,
                                                                           std::uint64_t GuestAttribute, std::uint64_t AttributeSize);
