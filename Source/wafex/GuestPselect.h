// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPselect(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t NFDS,
                                                                    std::uint64_t ReadFDs, std::uint64_t WriteFDs, std::uint64_t ExceptFDs,
                                                                    std::uint64_t Timeout, std::uint64_t SignalArg);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPselect32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS,
                                                                       std::uint64_t ReadFDs, std::uint64_t WriteFDs,
                                                                       std::uint64_t ExceptFDs, std::uint64_t Timeout32,
                                                                       std::uint64_t SignalArg32);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPselect32Time64(FEXCore::Core::CpuStateFrame* Frame,
                                                                            std::int32_t NFDS, std::uint64_t ReadFDs,
                                                                            std::uint64_t WriteFDs, std::uint64_t ExceptFDs,
                                                                            std::uint64_t Timeout64,
                                                                            std::uint64_t SignalArg32);
