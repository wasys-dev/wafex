// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSelect(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS,
                                                                   std::uint64_t GuestReadFDs, std::uint64_t GuestWriteFDs,
                                                                   std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSelect32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS,
                                                                      std::uint64_t GuestReadFDs, std::uint64_t GuestWriteFDs,
                                                                      std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSelectArgs32(FEXCore::Core::CpuStateFrame* Frame,
                                                                          std::uint64_t GuestSelectArgs);
