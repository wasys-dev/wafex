// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEFloat.h"

#include <cstdint>

namespace FEXCore::CPU {
enum class WasmSSEFMAOperation : uint32_t {
  MultiplyAdd,
  MultiplySubtract,
  NegatedMultiplyAdd,
  NegatedMultiplySubtract,
};
}

extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSSEResult WafexSSEFMA32(
  FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits);
extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSSEResult WafexSSEFMA64(
  FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, uint64_t LeftBits, uint64_t RightBits, uint64_t AddendBits);
