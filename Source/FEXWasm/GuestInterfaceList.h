// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestInterfaceList64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIfconf);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestInterfaceList32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIfconf);
