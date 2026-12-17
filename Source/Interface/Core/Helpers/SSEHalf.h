// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEFloat.h"

#include <cstdint>

namespace FEXCore::CPU {
enum class WasmSSEHalfDirection : uint32_t {
  F16ToF32,
  F32ToF16,
};
}

// Converts one low scalar lane. RoundingMode is the x86 RC encoding (0=nearest,
// 1=down, 2=up, 3=toward zero); the caller resolves MXCSR versus explicit RC.
// The returned low qword contains result bits and the high qword contains only
// newly raised MXCSR flags. The helper also ORs those flags into Frame->State.mxcsr.
extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSSEResult
WafexSSEHalfConvert(FEXCore::Core::CpuStateFrame* Frame, uint32_t Direction, uint32_t RoundingMode, uint64_t InputBits);
