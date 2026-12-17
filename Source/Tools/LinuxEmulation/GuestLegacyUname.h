// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestOldoldUname32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestOldUname32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput);
