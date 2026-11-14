// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPpoll64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds,
                                                                    std::uint64_t Nfds, std::uint64_t GuestTimeout,
                                                                    std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPpoll32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds,
                                                                    std::uint64_t Nfds, std::uint64_t GuestTimeout,
                                                                    std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize);
