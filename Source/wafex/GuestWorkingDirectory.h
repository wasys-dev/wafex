// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestChdir(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetcwd(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestBuffer, std::uint64_t Size);
