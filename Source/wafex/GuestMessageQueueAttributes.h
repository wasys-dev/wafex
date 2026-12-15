// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Adapts the x86-64 64-byte mq_attr wire layout to owned host buffers.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMqGetsetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                            std::uint64_t GuestNewAttr,
                                                                            std::uint64_t GuestOldAttr);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMqGetsetattr32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                            std::uint64_t GuestNewAttr,
                                                                            std::uint64_t GuestOldAttr);
