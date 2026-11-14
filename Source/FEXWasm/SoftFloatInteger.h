// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

using FEXWasmSoftFloatIntegerVector = uint32_t __attribute__((vector_size(16)));
static_assert(sizeof(FEXWasmSoftFloatIntegerVector) == 16);

extern "C" FEX_DEFAULT_VISIBILITY FEXWasmSoftFloatIntegerVector
FEXWasmSoftFloatFromInteger(FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, int64_t Value);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmSoftFloatToInteger(FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, uint32_t Truncate,
                          FEXWasmSoftFloatIntegerVector Value);
