// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestChdir(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestGetcwd(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestBuffer, std::uint64_t Size);
