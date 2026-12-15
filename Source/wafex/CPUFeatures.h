// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// These private host functions are imported by Wasm-generated guest blocks.
// Keep CPUID's four register results in a 16-byte vector so the Wasm ABI maps
// them directly to v128 instead of routing the result through JavaScript.
using FEXWasmCPUIDVector = std::uint32_t __attribute__((vector_size(16)));
static_assert(sizeof(FEXWasmCPUIDVector) == 16);

extern "C" FEX_DEFAULT_VISIBILITY FEXWasmCPUIDVector FEXWasmCPUID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function,
                                                                    std::uint64_t Leaf);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmXGetBV(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmCycleCounter(FEXCore::Core::CpuStateFrame* Frame);
