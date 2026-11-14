// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestProcessVMReadv(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                      uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                      uint64_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestProcessVMWritev(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                       uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                       uint64_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestProcessVMReadv32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                        uint32_t LocalIovCount, uint64_t RemoteIov, uint32_t RemoteIovCount,
                                                                        uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestProcessVMWritev32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                         uint64_t LocalIov, uint32_t LocalIovCount, uint64_t RemoteIov,
                                                                         uint32_t RemoteIovCount, uint32_t Flags);
