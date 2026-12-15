// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 sched_getaffinity adapter. Returns the kernel-reported byte count or
// the negated errno value, copying only the returned bytes to the guest mask.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSchedGetaffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t Size,
                                                                        uint64_t GuestMask);

// i386 sched_getaffinity returns the compat bitmap byte count and copies only
// that prefix of the mask.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSchedGetaffinity32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                          uint32_t Size, uint64_t GuestMask);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSchedSetaffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                        uint64_t Size, uint64_t GuestMask);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSchedSetaffinity32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                          uint32_t Size, uint64_t GuestMask);
