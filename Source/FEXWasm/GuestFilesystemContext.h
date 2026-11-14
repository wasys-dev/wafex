// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestOpenTree64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint64_t GuestPath, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFsopen64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFilesystemName, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFspick64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint64_t GuestPath, std::uint32_t Flags);
