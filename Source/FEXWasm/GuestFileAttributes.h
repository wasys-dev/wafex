// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFchownat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                       std::uint32_t Owner, std::uint32_t Group, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFchmodat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                       std::uint32_t Mode);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFchmodat2_64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath,
                         std::uint32_t Mode, std::int32_t Flags);
