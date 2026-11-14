// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSetgroups64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Count, std::uint64_t GuestGroups);

// i386 legacy setgroups consumes 16-bit gid_t values and a guest pointer.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSetgroups16(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Count, std::uint32_t GuestGroups);
