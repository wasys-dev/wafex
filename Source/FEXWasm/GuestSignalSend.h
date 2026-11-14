// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSigqueueinfo64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID,
                                                                             std::int32_t Signal, std::uint64_t GuestInfo);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTgsigqueueinfo64(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t TGID, std::int32_t TID,
                                                                              std::int32_t Signal, std::uint64_t GuestInfo);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSigqueueinfo32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PID,
                                                                             std::int32_t Signal, std::uint64_t GuestInfo);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestTgsigqueueinfo32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t TGID, std::int32_t TID,
                                                                              std::int32_t Signal, std::uint64_t GuestInfo);
