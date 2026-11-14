// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestNameToHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                                                           std::uint64_t GuestPath, std::uint64_t GuestHandle,
                                                                           std::uint64_t GuestMountID, std::int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestOpenByHandleAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MountDirFD, std::uint64_t GuestHandle, std::int32_t Flags);

// x86-32 syscall wrappers keep the fixed file_handle header ABI unchanged
// while enforcing 32-bit guest-address bounds for its nested flexible data.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestNameToHandleAt32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                                                             std::uint32_t GuestPath, std::uint32_t GuestHandle,
                                                                             std::uint32_t GuestMountID, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestOpenByHandleAt32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MountDirFD, std::uint32_t GuestHandle, std::int32_t Flags);
