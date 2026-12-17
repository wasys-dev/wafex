// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMReadv(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                      uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                      uint64_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMWritev(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                       uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                       uint64_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMReadv32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                        uint32_t LocalIovCount, uint64_t RemoteIov, uint32_t RemoteIovCount,
                                                                        uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMWritev32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                         uint64_t LocalIov, uint32_t LocalIovCount, uint64_t RemoteIov,
                                                                         uint32_t RemoteIovCount, uint32_t Flags);
