// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSigAction32(FEXCore::Core::CpuStateFrame* Frame, int32_t Signal,
                                                                   uint64_t GuestAction, uint64_t GuestOldAction);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRtSigAction32(FEXCore::Core::CpuStateFrame* Frame, int32_t Signal,
                                                                     uint64_t GuestAction, uint64_t GuestOldAction, uint64_t SigSetSize);
