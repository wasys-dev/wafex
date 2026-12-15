// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestGetcpu64(FEXCore::Core::CpuStateFrame* Frame, uint64_t CpuOut, uint64_t NodeOut,
                                                                uint64_t Cache);
