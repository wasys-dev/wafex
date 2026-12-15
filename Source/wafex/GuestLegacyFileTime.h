// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFutimesat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestUtime32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestTimes);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestUtimes32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestTimes);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFutimesat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestTimes);
