// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestStatFS(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFstatFS(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestStatFS32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFstatFS32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestStatFS64_32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t Size,
                        std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFstatFS64_32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t Size,
                         std::uint64_t GuestOutput);
