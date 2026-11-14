// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSyslog64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Type, std::uint64_t GuestBuffer, std::int32_t Length);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSyslog32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Type, std::uint32_t GuestBuffer, std::int32_t Length);
