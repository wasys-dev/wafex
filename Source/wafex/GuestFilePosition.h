// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86 compat _llseek adapter. GuestResult is a 32-bit guest address even
// though the Wasm process uses 64-bit host pointers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestLLseek32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                                                                     std::uint32_t OffsetHigh, std::uint32_t OffsetLow,
                                                                     std::uint32_t GuestResult, std::uint32_t Whence);
