// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSetSockOpt(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level,
                                                                  int32_t Option, uint64_t GuestOptval, uint32_t GuestOptlen);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestGetSockOpt(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level,
                                                                  int32_t Option, uint64_t GuestOptval, uint64_t GuestOptlenPointer);
