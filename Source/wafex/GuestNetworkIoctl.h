// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNetworkIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t Argument);

// i386 fixed-layout network interface ioctls use a 32-byte ifreq and a
// 32-bit guest address.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNetworkIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint32_t Argument);
